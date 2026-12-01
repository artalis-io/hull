# Hull app-facing API reference

Moved out of `CLAUDE.md` (which is the contributor guide and has a size
budget). This is the reference for the stdlib, middleware, and the
WebSocket / SSE / multipart / static / SMTP / timer / WASM compute / GPU /
buffer / TUI surfaces that apps call. Lua and JS are functionally
equivalent; JS uses camelCase.

**JS compatibility note (audit 18):** in the JS runtime the built-in
prototypes (`Object.prototype`, `Array.prototype`, `Promise.prototype`, the
iterator prototypes, ...) are frozen and the standard global bindings
(`Object`, `Array`, `JSON`, `Promise`, `parseInt`, ...) are non-writable +
non-configurable before any app code runs, so the stdlib cannot have an
intrinsic patched out from under it. Ordinary code is unaffected: subclassing a
built-in, assigning `this.name`/`this.message` in an `Error` subclass, and
overriding a method on your OWN object or prototype all work. Only a *polyfill
that mutates a built-in prototype or reassigns a standard global* (e.g.
`Array.prototype.flatMap = ...`, `globalThis.Promise = MyPromise`) now throws a
`TypeError` at load - define such helpers as your own functions instead.

**Module namespaces.** Most modules are top-level (`hull/db`, `hull/json`,
`hull/http-client`); strictly-web ones live under `hull/web/*`. `hull/net/*`
holds raw transport primitives (today `hull/net/unix-socket`: bytes over a
declared Unix-domain socket). Protocol clients - `hull/http-client`,
`hull/web/ws-client`, `hull/smtp`, `hull/ssh` - stay where they are, even when
they open their own connections.

## Database connections (`hull/db`)

Handles-only API: there is no top-level `db.*`; every query goes through a
connection object. Semantics (per-connection `async`/`udf`, the registry, the
`db.async` + `:memory:` caveat, dynamic-connection policy) are in `CLAUDE.md`
("PostgreSQL + multi-backend DB").

```lua
local db = require("hull.db").default()   -- the default connection (-d / "default")
db.query("SELECT ...", { ... })
db.exec("INSERT ...", { ... })
local cache = require("hull.db").connect("cache")  -- a named connection
cache.query(...)
local tmp = require("hull.db").open(dsn)   -- a caller-owned dynamic connection
tmp.query(...); tmp.close()                -- app owns it: close() or let GC finalize
```

```javascript
import { db as dbModule } from "hull:db";
const db = dbModule.default();            // JS: acquire the default connection
db.query("SELECT ...", [ ... ]);
const cache = dbModule.connect("cache");
const tmp = dbModule.open(dsn);           // caller-owned dynamic connection
tmp.query(...); tmp.close();
```

**Transactions never span a wait.** The default, named and internal
connections are each ONE connection shared by every request, SSE event and
timer. While a handler waits (`http.fetch`, `db.async`, `hull.sleep`,
`compute.async`, `worker.dispatch`, `smtp.send`, a multipart body read, a
task's `wait`) other handlers run on the same connection, so a transaction
cannot stay open across the wait: the wait raises `... cannot wait while a
transaction is open on database connection 'NAME'`. Commit or roll back
first, or do the waiting outside. A `db.open` handle counts too (`'db.open'`):
an app may keep one at module level and use it from every request, so it is
shared just the same. For the same reason `db.batch(fn)` takes a synchronous
`fn`: in JS an `async` function is refused with a `TypeError` before the batch
begins, and a function that returns a Promise / thenable is refused with the
batch rolled back (it used to commit at the first `await`, running the rest in
autocommit) - in a `worker.dispatch` function as well. Only the batch is
rolled back: an async function `fn` called (`() => saveAll()`) still runs, and
its statements after its first `await` each commit on their own, so call only
synchronous code inside a batch. A transaction an entry leaves open - a request, middleware, SSE
event, timer or WebSocket callback that returned, raised or parked - is rolled
back right then, and again before any entry starts or a parked handler
resumes, so no other code ever runs inside it. `conn.in_transaction()` (JS
`conn.inTransaction()`) says whether a connection is inside a transaction (a
`db.batch`, or a raw `BEGIN`); `false` where the backend cannot tell. The
`hull/jobs` workflow waits (`ctx.sleep`, `ctx.wait_signal`) refuse inside one,
since they suspend the workflow by unwinding, which rolled their own record
back with the batch.

**`db.async` runs one statement on a pooled worker connection**, which the next
`db.async` op on that thread reuses. A transaction cannot span ops there: an op
that leaves its worker connection inside a transaction (`BEGIN`, `START
TRANSACTION`, a multi-statement string that opens one) has it rolled back and
fails with `a transaction cannot span db.async operations ...`. Use `db.batch`
on the connection for a transaction. Inside a `worker.dispatch` function,
`db.batch` works as it does on the event loop: a nested batch is a savepoint,
and a batch that raises rolls back everything it wrote, nested batches
included. A `db.async.query` result is copied on the worker thread before it
reaches the VM, so it is held to the submitting VM's heap limit (and at most
256 MB): a bigger one fails with `result too large`, and the copy is charged to
the op's instruction budget (audit 15). The rest of such a reply is not read: a
Postgres / MySQL connection is closed at the next row and reopened by the next
call (audit 16).

**`conn.wait_notify(channel, timeout_ms)`** (`conn.waitNotify`) parks on the
`db.async` pool until a Postgres `NOTIFY` on `channel` (`true`) or the timeout
(`false`). The timeout is clamped to 0..60000 ms, and on a backend without
LISTEN/NOTIFY (`conn.dialect.supports_notify` false: SQLite, MySQL, DuckDB) the
call raises at once instead of returning `false` (audit 14).

Named and dynamic connections are declared in the manifest. A DSN of exactly
`"$VAR"` / `"${VAR}"` is an env reference resolved at open time.

**Every referenced variable must be declared**, in `secrets` or in `env`, or the
app fails to load with a message naming the field and the variable. List it in
`secrets` when only the manifest should read it: a secret reaches the connection
or allowlist that names it and is never readable through `env.get`. List it in
`env` only if scripts also need it. The same rule covers every field that
accepts a reference: `hosts`, `databases.named`, `databases.internal`, `databases.dynamic.hosts`,
`kv.dynamic.hosts`, `ssh.connect.hosts` and `ssh.tunnel.hosts`. (Without it, a
reference could read any variable in the environment, an SQLite file name, for
instance, can be read back with `PRAGMA database_list`.)

```lua
app.manifest({
    modules = { "hull/db@1" },
    secrets = { "DATABASE_URL" },          -- readable by "$DATABASE_URL" only
    databases = {
        named = {
            cache   = "./cache.db",       -- SQLite file (literal; under the app dir)
            primary = "$DATABASE_URL",    -- postgres:// from $DATABASE_URL (env ref)
        },
        dynamic = { hosts = { "*.rds.amazonaws.com" }, schemes = { "postgres" } },
        internal = "$HULL_INTERNAL_URL",  -- the stdlib's own _hull_* tables (optional)
    },
})
```

A file DSN (SQLite / DuckDB, literal or `"$VAR"`) must name a file inside the
app directory: a relative one is opened under it, and `..`, a path elsewhere,
or a symbolic link on the way to the file (or at it, or at its `-wal` / `-shm`
/ `-journal`) is refused when the connection opens (audit 34).

**MySQL 8 `caching_sha2_password` without verified TLS.** When the server has
not cached an account's hash it asks for the password itself ("full
authentication"). Hull sends it in the clear only over TLS whose certificate
was verified (`sslmode=verify-full` / `verify-ca`). Over unverified TLS
(`sslmode=require`, or `prefer` against a TLS server) it refuses: the server
reads the answer as the cleartext password on any TLS session. On a
connection without TLS (`sslmode=disable`, or `prefer` against a server that
offers none) it sends it RSA-encrypted to the server's public key, which the
DSN must name (the session itself is then unencrypted; only the password is
protected):

| DSN option | Meaning |
|---|---|
| `server_public_key=keys/mysql.pem` | Pin the key: a PEM file (the server's `public_key.pem`, or `SHOW STATUS LIKE 'Caching_sha2_password_rsa_public_key'`). In a manifest DSN the path is relative to the app directory (or `@state/...`) and may not leave it; with `-d` it is used as given and must be readable under the sandbox. |
| `server_public_key=-----BEGIN%20PUBLIC%20KEY-----%0A...` | Pin the key inline: the PEM itself, percent-encoded (newlines as `%0A`). The only form a `db.open` DSN may use - a file path there is refused. |
| `get_server_public_key=true` | Ask the server for its key. The connection has no TLS here, so whoever answers can send their own key and read the password: an explicit opt-in, WARNed once per account. |

With neither, full authentication fails with a hint. Once the server has
cached the hash (after any successful full authentication), the fast path
needs none of this.

**MySQL / MariaDB / Postgres: no session state across entries.** Every
connection a request (or timer, SSE event, WebSocket callback, task,
`app.main` stretch) used is reset when it ends or waits: MySQL
`COM_RESET_CONNECTION`, Postgres `DISCARD ALL`. A user variable, a `SET
search_path` / `SET time_zone`, a temporary table or a prepared statement does
not survive into the next entry, nor across a wait inside one, and the next
entry always starts in autocommit. `db.async` worker connections are reset
after every op. `conn.last_id()` (`conn.lastId()`) on a shared connection is
reliable only when read immediately after the INSERT, with no await (or other
wait) in between: another entry's INSERT on the same connection, or the reset
at the wait, replaces it. Statements whose only point is session state that outlives
the statement are refused before they reach the server, with an error naming
the statement and this escape hatch:

| Backend | Refused |
|---|---|
| MySQL / MariaDB | `SET autocommit` (any spelling, `SET @@session.autocommit`, a multi-assignment `SET` that includes it), `LOCK TABLES` / `UNLOCK TABLES`, `LOCK INSTANCE FOR BACKUP` / `UNLOCK INSTANCE`, `XA ...`, `GET_LOCK` / `RELEASE_LOCK` / `RELEASE_ALL_LOCKS`, `FLUSH TABLES ... WITH READ LOCK` / `FOR EXPORT`, `BACKUP LOCK` / `BACKUP STAGE`, `SET SESSION` / `GLOBAL TRANSACTION ...` (a bare `SET TRANSACTION`, which applies to the next transaction only, is allowed), `SET NAMES` / `SET CHARACTER SET`, `SET ROLE` |
| Postgres | `pg_advisory_lock`, `pg_advisory_lock_shared`, `pg_try_advisory_lock[_shared]`, `pg_advisory_unlock[_shared|_all]` (use the transaction-scoped `pg_advisory_xact_lock` family), `SET [SESSION] ROLE` / `RESET ROLE`, `SET` / `RESET SESSION AUTHORIZATION`, `SET SESSION CHARACTERISTICS` / `SET default_transaction_*` (`SET LOCAL ...` is allowed), `set_config()` of those, `LISTEN` / `UNLISTEN` (use `conn.wait_notify`), `PREPARE TRANSACTION` |

Use `db.batch(fn)` or a plain `BEGIN` / `START TRANSACTION` ... `COMMIT` /
`ROLLBACK` for transactions. The check reads every statement of a
multi-statement string and errs on the side of refusing: text it cannot read
the way the server does (a backslash, a MySQL `/*! ... */` comment, an
unterminated quote or comment) counts quotes and comments as code, and so do a
Postgres `$$` body and a MySQL `PREPARE ... FROM '...'` string. Migration files
are checked too (Hull's own migration lock is not affected).

When you need such a statement, declare a **dedicated named connection with
`session_control`**:

```lua
app.manifest({
    modules = { "hull/db@1" },
    secrets = { "DATABASE_URL" },
    databases = { named = {
        locks = { dsn = "$DATABASE_URL", session_control = true },
    } },
})
local locks = require("hull.db").connect("locks")
locks.exec("LOCK TABLES ledger WRITE")    -- allowed here, refused elsewhere
```

```javascript
app.manifest({
    modules: ["hull/db@1"],
    secrets: ["DATABASE_URL"],
    databases: { named: { locks: { dsn: "$DATABASE_URL", sessionControl: true } } },
});
```

What you do with its session is your responsibility; Hull still resets it at
every entry boundary (so a `LOCK TABLES` or `GET_LOCK` never outlives the
request that took it), refuses to reconnect it silently when it is lost
mid-entry (calls fail until the entry ends), never uses it for the standard
library (a stdlib call on it fails), and does not allow it as `default`. A
stored procedure can still change the session from inside; the reset bounds
that to the entry.

**MySQL / MariaDB: `_hull_*` collation.** Hull creates its own tables with
a NO PAD binary collation (`utf8mb4_0900_bin` on MySQL 8.0.17+,
`utf8mb4_nopad_bin` on MariaDB) so role names, inbox ids, user ids and dedup
keys compare exactly (the server default `utf8mb4_0900_ai_ci` makes
`'Admin' = 'admin'`, and `utf8mb4_bin`, which Hull used before, makes
`'alice' = 'alice '`).
Tables created by an older Hull keep the case- and accent-insensitive
collation - nothing converts them and nothing warns. Convert them once with
`ALTER TABLE <t> CONVERT TO CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin`
(MariaDB: `utf8mb4_nopad_bin`) for
each `_hull_*` table (with `FOREIGN_KEY_CHECKS = 0` around it); CLAUDE.md
("MySQL/MariaDB specifics") has the generator query.

**`@state/` DSNs** (app.main tools; platform gap 3). An app that declares a
per-user state directory (`state = { name = "hsctl" }`, see docs/cli_mode.md
"A per-user state directory") may put a `databases.named` / `databases.internal`
file DSN, and a `db.open` one, under it as `"@state/<file>"` - confined to that
directory the way an app-relative DSN is to the app directory. And
`databases.named.default = "@state/data.db"` names the app's **default**
database when no `-d` is given: the implicit default is replaced once the
manifest is read, the migrations run on the named one, its internal database
is `<state>/.hull/internal.db`, and `hull migrate` / `hull agent db` with no
`-d` open the same file. An operator's `-d` still wins.

**`databases.internal`** (optional). Where the stdlib keeps its own `_hull_*`
tables: sessions, auth-flows tokens and lockouts, TOTP, the audit log, RBAC,
idempotency keys and (when declared) attachment metadata. Point it at a database (or a
schema) reached under a role your app's connection has **no grants on**, and
the database itself keeps app SQL away from those tables. Without it, on a
SQLite app, Hull keeps them in a SQLite file of its own - `<app>/.hull/internal.db`
(or `<database>.hull-internal` beside a `-d` database outside the app directory;
a separate in-memory database for an in-memory app) - never in the app's
database file, and moves them there from the app database on the first start
(`--keep-internal-in-app-db` keeps the old layout for one release; see
[design/internal_db_separation.md](design/internal_db_separation.md)). On a
Postgres / MySQL / DuckDB default connection with none declared they share the
app's connection, and Hull's check of the SQL text is the only separation -
SQL that builds a table name at run time can get past it there, so Hull logs a
warning at startup. Postgres sketch:

```sql
CREATE ROLE hull_internal LOGIN PASSWORD '...';
CREATE SCHEMA hull_internal AUTHORIZATION hull_internal;
ALTER ROLE hull_internal SET search_path = hull_internal;
REVOKE ALL ON SCHEMA hull_internal FROM PUBLIC;   -- the app role gets nothing
```

Outbox, inbox and jobs deliberately stay on the app's connection: their rows
must commit in the same transaction as the app's own writes. Attachment
metadata does too unless `databases.internal` is declared (Hull's own file
never holds it: a delete must roll back with the app's batch). Search (its index
reads app tables) and the KV SQL store (on the connection you open it with)
stay there too. Those tables keep the SQL-text check only.

## Stdlib Middleware

### Middleware Factory Pattern

All middleware modules follow the same contract:

```lua
local mod = require("hull.<module>")
local mw = mod.middleware(opts)   -- factory returns a middleware function
-- mw signature: function(req, res) -> 0 | 1
--   0 = continue to next middleware / handler
--   1 = short-circuit (response already sent)
```

Both runtimes read a numeric return the same way (audit 17): truncated toward
zero, so `1.5` stops and `0.5` continues, and only the sign counts after that
(`2^32` stops; it used to wrap to `0`). A negative number, a raised error, or
(JS) a `valueOf` that throws answers 500. `nil` / `undefined` / `NaN` continue.

Middleware is **synchronous**. Keel runs the next middleware and the handler on
the connection as soon as it returns, so in JS:

- an `async` middleware, or any middleware returning a Promise / thenable, is an
  error: the request is answered 500 (its Promise used to coerce to `0`,
  "continue" - an awaited auth check let every request through);
- a Hull async op called from middleware (`hull.sleep`, `db.async.*`,
  `http.fetch`, `compute.async`, `gpu.async`, `worker.dispatch`, `smtp.send`)
  throws a `TypeError`, and a `req.multipart()` read that must wait for more
  body fails - do async work in the route handler.

Register with `app.use(method, pattern, mw)`:
- `"*"` method = match any method
- `"/*"` pattern = prefix match all paths
- `"/api/*"` = prefix match under `/api/`

### Module Reference

| Module | Lua | JS | Purpose |
|--------|-----|-----|---------|
| `cors` | `hull.web.middleware.cors` | `hull:web:middleware:cors` | CORS headers + preflight handling |
| `ratelimit` | `hull.web.middleware.ratelimit` | `hull:web:middleware:ratelimit` | In-memory rate limiting with configurable windows |
| `csrf` | `hull.web.middleware.csrf` | `hull:web:middleware:csrf` | Stateless CSRF token generation/verification |
| `auth` | `hull.web.middleware.auth` | `hull:web:middleware:auth` | Session-based and JWT-based authentication middleware |
| `oauth` | `hull.web.middleware.oauth` | `hull:web:middleware:oauth` | OIDC / OAuth 2.0 Authorization Code + PKCE (Google, Microsoft, generic IdPs) |
| `totp` | `hull.web.middleware.totp` | `hull:web:middleware:totp` | RFC 6238 TOTP 2FA with QR enrollment, recovery codes, replay-protection, optional at-rest encryption |
| `auth-flows` | `hull.web.auth-flows` | `hull:web:auth-flows` | Registration, email-verify, login, password-reset, magic-link, email-change. HMAC-signed single-use tokens, PBKDF2, app-provided storage + templates |
| `envelope` | `hull.crypto.envelope` | `hull:crypto:envelope` | HMAC-signed JSON-payload stateless tokens (`base64url(payload) "." hex(HMAC)`). Used internally by `hull/web/auth-flows` and `hull/web/middleware/oauth`; available standalone for any app that wants a tamper-detectable signed envelope without DB state |
| `crypto` | `hull.crypto` | `hull:crypto` | Primitives: `sha256`/`sha512`/`sha1`, `hmac_sha256` (+`_verify`), `hmac_sha1`, `hash_password`/`verify_password` (PBKDF2), `ed25519_*`, `verify` and `sign` (RS256/384/512, PS256, ES256/384 over a PEM key; ECDSA as raw r||s, RSA modulus-length), `rsa_private_pem(n, e, d, p, q)` (JS `rsaPrivatePem`: a PKCS#1 PEM from RSA components, CRT values derived, key checked), `key_from_env(var)` (JS `keyFromEnv`: a 32-byte secretbox key read from an allowlisted environment variable into C-owned memory; the handle seals and opens but never yields the bytes), `x25519`, `secretbox`/`box`, `auth`, `random`, `random_token(n [, "hex"])` (JS `randomToken`: `n` random bytes as unpadded base64url or hex, for ids, nonces and secrets), and `constant_time_eq(a, b)` for comparing secrets (never `==`); both runtimes have the SSH set (`gcm_seal`/`gcm_open`, `aes256ctr`, `chacha20(key, nonce12, counter, data)` and `poly1305(key, msg)` (RFC 8439, raw: the caller composes the AEAD), `bcrypt_pbkdf` / `bcrypt_pbkdf_env(var, ...)`, `BCRYPT_MAX_ROUNDS`; JS `gcmSeal` -> `{ ciphertext, tag }`, `gcmOpen` -> ArrayBuffer or `null` for a tag that does not verify, `aes256ctr`, `chacha20`, `poly1305`, `bcryptPbkdf` / `bcryptPbkdfEnv`). **Bytes in, bytes out:** keys, nonces, signatures, tags, digests and ciphertexts are raw bytes of their exact size (a Lua string; a JS `ArrayBuffer` out, any buffer in), never hex; keypairs are `pk, sk` in Lua and `{ publicKey, secretKey }` in JS. For hex or base64, wrap with `hull.encoding` (`encoding.hex.encode(crypto.sha256(s))`). `hash_password`'s stored `pbkdf2:...` string is the one text format. **Bytes vs text:** a Lua string is its bytes; in JS pass bytes as a buffer (`encoding.bytes.toU8(s)`), since a JS string is taken as text and hashed as its UTF-8 |
| `encoding` | `hull.encoding` | `hull:encoding` | Byte <-> text codecs: `hex`, `base64` (`{ url = true }` for base64url), `base32`, `utf8` (text <-> UTF-8 bytes, strict), and `url` (RFC 3986 percent-encoding: `url.encode(s, { keep = "..." })`, `url.decode(s, { form = true })` reads `+` as a space and leaves a value with a malformed escape, escapes that are not UTF-8, or (JS) a lone surrogate as written - the same in both runtimes, never throwing on a string); strict decoding by default (`{ lenient = true }` skips whitespace). A refused decode is `nil, reason` in Lua (`bad_length`, `invalid_char`, `bad_padding`, `non_canonical`, `invalid_utf8`); in JS `decode` returns `null` and `why(same args)` gives the same reason. JS also has `bytes.toU8` / `bytes.fromBuffer`. See [encoding_consolidation_plan.md](encoding_consolidation_plan.md) |
| `hkdf` | `hull.crypto.hkdf` | `hull:crypto:hkdf` | HKDF-SHA256 (RFC 5869): `derive(ikm, length, { salt?, info? })`, plus `extract(salt, ikm)` / `expand(prk, info, length)`. Several independent keys from one high-entropy secret, each bound to its `info` label (at most 8160 bytes). Not a password hash (`crypto.hash_password` is). Lua returns a byte string, JS an ArrayBuffer |
| `otp` | `hull.crypto.otp` | `hull:crypto:otp` | HOTP (RFC 4226): `hotp(key, counter, digits?)` and `step(now, period?)` for TOTP (RFC 6238). The algorithm under `hull/web/middleware/totp` |
| `sealbox` | `hull.crypto.sealbox` | `hull:crypto:sealbox` | Versioned secretbox sealing under a keyring (`keyring` / `seal` / `open`), with an optional context bound into the sealed frame. Keys may be 32-byte strings or `crypto.key_from_env` handles; `keyring_from_env{ keys = { [1] = "VAR" }, current = 1 }` (JS `keyringFromEnv`) builds a keyring of held keys. `open` returns `value, version` or `nil, reason` in Lua and `[value, null, version]` or `[null, reason]` in JS (reason `unknown_version` or `open_failed`). Backs `hull/kv`'s `encrypt` option (see [kv_cache.md](kv_cache.md#encryption-at-rest)) and TOTP's encrypted secrets |
| `pwned` | `hull.web.pwned` | `hull:web:pwned` | k-anonymity pwned-password check via HIBP range API. Hashes the password SHA-1 client-side, sends only the first 5 hex chars over the wire, scans the returned suffix list locally. Apps must add `api.pwnedpasswords.com` to `manifest.hosts`. Fail-open on HIBP outage (a network failure or non-200); a [runtime refusal](#runtime-refusal-codes) (`busy` - e.g. 64 fetches already in flight on the VM - or `wait_refused`) and a `manifest.hosts` that certainly does not admit the endpoint are raised, not taken for an outage, so the request fails instead of accepting an unchecked password (audit 35). Used internally by `hull/web/auth-flows` when `check_pwned_passwords = true` |
| `audit-log` | `hull.web.middleware.audit-log` | `hull:web:middleware:audit-log` | Append-only sign-in / auth event log + per-device grouping. `record(user_id, kind, req, opts)`, `list(user_id, opts)`, `list_devices(user_id, opts)`, `is_new_device(user_id, req, opts)`. Fingerprint = `sha256(family_os|ip_prefix)[:16]`. Owns `_hull_audit_log`. Composes with auth-flows (emits events when `sign_in_log = true`), with session (per-device summary via `list_devices`), or standalone for app-recorded kinds (`api_token_issued`, `admin_impersonate`, etc.). `init`'s `retain_days` (`retainDays`, default 365) must be a finite number in (0, 36500]; anything else raises - `null` / `false` used to delete every row and a string disabled pruning (audit 26) |
| `session` | `hull.web.middleware.session` | `hull:web:middleware:session` | Server-side sessions backed by SQLite |
| `logger` | `hull.web.middleware.logger` | `hull:web:middleware:logger` | Request logging with logfmt output and request IDs |
| `transaction` | `hull.web.middleware.transaction` | `hull:web:middleware:transaction` | Wraps handlers in `db.batch()` (BEGIN IMMEDIATE..COMMIT) |
| `idempotency` | `hull.web.middleware.idempotency` | `hull:web:middleware:idempotency` | Idempotency-Key middleware with response caching |
| `outbox` | `hull.web.middleware.outbox` | `hull:web:middleware:outbox` | Transactional outbox for reliable side-effect delivery |
| `inbox` | `hull.web.middleware.inbox` | `hull:web:middleware:inbox` | Inbox deduplication for incoming events/webhooks |
| `cookie` | `hull.web.cookie` | `hull:web:cookie` | Cookie parse/serialize helpers |
| `jwt` | `hull.jwt` | `hull:jwt` | JWT sign/verify (HMAC-SHA256) |
| `template` | `hull.template` | `hull:template` | HTML template engine with inheritance, includes, filters |
| `validate` | `hull.validate` | `hull:validate` | Declarative input validation with schema rules |
| `form` | `hull.web.form` | `hull:web:form` | URL-encoded form body parsing |
| `i18n` | `hull.i18n` | `hull:i18n` | Internationalization: locale detection, translations, formatting |
| `csv` | `hull.csv` | `hull:csv` | CSV parse/encode (RFC 4180) |
| `tar` | `hull.archive.tar` | `hull:archive:tar` | ustar archive parse/create/extract/pack (extract/pack compose the fs capability) |
| `qrcode` | `hull.qrcode` | `hull:qrcode` | QR Code generator (ISO/IEC 18004), pure Lua/JS |
| `search` | `hull.search` | `hull:search` | Full-text search (SQLite FTS5) |
| `kv` | `hull.kv` | `hull:kv` | Portable key/value STORE: `open{backend,namespace}` -> handle (`get/set/delete/exists/incr/cas/scan/clear/cleanup/stats/caps`). Backends: memory / sqlite / postgres (over an existing `hull/db` conn). Durable, no eviction unless asked; binary-safe bytes. See [docs/kv_cache.md](kv_cache.md). Optional `encrypt` keyring seals values at rest. A `ttl` / `default_ttl` is a finite number of seconds from 0 to 100 years (3153600000; or `false` = no expiry) and `max_items` / `max_bytes` a non-negative integer: NaN, infinity, negatives and a longer ttl raise `invalid_argument` (audit 12, audit 14). `incr` takes an integer amount (a safe integer in JS) and raises `overflow` for a result past the range (64-bit in Lua, 2^53 in JS), as Valkey INCRBY refuses (audit 21) |
| `cache` | `hull.cache` | `hull:cache` | In-process value memoizer (`cache.new`/`get/set/fetch`; `fetch` does not cache a `nil` / `null` / `undefined` result, and in JS a Promise result is dropped once it rejects or resolves to null) PLUS `cache.open{backend,namespace,max_bytes,default_ttl}` -> byte-oriented, LRU-evicting CACHE handle (memory / sqlite). Ephemeral + bounded; distinct from `hull/kv` (see [docs/kv_cache.md](kv_cache.md)). `cache.new`'s `max_entries` (`maxEntries`) is a positive integer and every ttl a finite number of seconds >= 0: NaN, infinity, negatives (and a zero `max_entries`) raise (audit 12) |
| `rbac` | `hull.web.middleware.rbac` | `hull:web:middleware:rbac` | Role-based access control |
| `health` | `hull.web.middleware.health` | `hull:web:middleware:health` | Health check + readiness endpoints |
| `etag` | `hull.web.middleware.etag` | `hull:web:middleware:etag` | ETag response helpers with 304 Not Modified |
| `db.udf` | `db.udf.register/unregister` | `db.udf.register/unregister` | User-defined SQL functions (Lua/JS callbacks or WASM) |
| `image` | `hull.image` | `hull:image` | Image decode/encode (stb_image), raw pixel buffers |
| `ws-server` | `hull.web.ws-server` | `hull:web:ws-server` | WebSocket server (`app.ws`, `broadcast`, `connections`; JS `wsServer`) |
| `ws-client` | `hull.web.ws-client` | `hull:web:ws-client` | WebSocket client (`connect`; JS `wsClient.connect`) |
| `ssh` | `hull.ssh` | `hull:ssh` | SSH-2 client: exec, SFTP, WebSocket-relay tunnels, host-key trust stores; reach granted by `manifest.ssh`. See [SSH client](#ssh-client-hullssh) and [ssh.md](ssh.md) |
| `sse` | `hull.web.sse` (decorates `app.sse`) | `hull:web:sse` (decorates `app.sse`) | Server-Sent Events |
| `sse-client` | `hull.sse-client` | `hull:sse-client` | Server-Sent Events client: the HTML standard's event-stream parser over `http-client`'s `async.stream`. See [Streamed responses](#streamed-responses-httpasyncstream-and-hullsse-client) |
| `json` | `hull.json` | (built-in) | JSON encode/decode |

### Module APIs

**cors.middleware(opts)**. CORS headers + OPTIONS preflight.
- `opts.origins`. List of allowed origins (default: `{"*"}`)
- `opts.methods`. Allowed methods string (default: `"GET, POST, PUT, DELETE, OPTIONS"`)
- `opts.headers`. Allowed headers string (default: `"Content-Type, Authorization"`)
- `opts.credentials`. Boolean, send `Access-Control-Allow-Credentials` (default: `false`)
- `opts.max_age`. Preflight cache seconds (default: `86400`)
- Returns `1` on OPTIONS preflight (sends 204), `0` otherwise.

**ratelimit.middleware(opts)**. Per-key request rate limiting (in-memory, resets on restart).
- `opts.limit`. Max requests per window (default: `60`); a finite number >= 1.
- `opts.window`. Window in seconds (default: `60`); a finite number > 0.
  Anything else for either raises when the middleware is created (audit 44:
  a 0 / negative / NaN limit denied everything, a 0 / negative window never
  limited, a NaN window blocked a key for good).
- `opts.key`. String or `function(req) -> string` (default: per client IP). The function must return a string or a number synchronously; anything else (a table / object, a Promise from an `async` key function) raises, since a fresh object per request was a fresh bucket and nothing was limited.
- Sets `X-RateLimit-Limit`, `X-RateLimit-Remaining`, `X-RateLimit-Reset` headers.
- Returns `1` on limit exceeded (sends 429 + JSON, with a `Retry-After`
  header: the whole seconds until the window resets, at least 1), `0`
  otherwise.
- A key whose allowance is spent (`count >= limit`, not only one already
  refused) is kept apart from the LRU bucket store until its window ends, so
  flooding other keys to evict it does not buy a fresh allowance.

**csrf.middleware(opts)**. Stateless CSRF protection using HMAC tokens.
- `opts.secret`. HMAC secret (required)
- `opts.session_key`. Key in `req.ctx` for session ID (default: `"session_id"`) [Lua]
- `opts.max_age`. Max token age in seconds (default: `3600`)
- `opts.header_name`. Header to read token from (default: `"x-csrf-token"`)
- `opts.field_name`. Form field name (default: `"_csrf"`)
- `opts.safe_methods` / `safeMethods`. Methods that skip verification (default: `{"GET","HEAD","OPTIONS"}`; JS honours it too since audit 6).
- Safe methods: generates token → `req.ctx.csrf_token`.
- Unsafe methods: verifies token from header or form field.
- Returns `1` on verification failure (sends 403 + JSON), `0` otherwise.
- Helpers: `csrf.generate(session_id, secret)`, `csrf.verify(token, session_id, secret, max_age)`.
- **Body size caps (bounded work per request):** when reading the CSRF
  token from a url-encoded form body, the middleware caps total body at
  **1 MiB**, max **256** form pairs, and (Lua) max **4 KiB** per individual
  pair. Requests exceeding the body cap get **413**. Large multipart
  uploads should use a multipart parser BEFORE `csrf.middleware` in the
  stack. By the time CSRF sees the body, it should already be the
  pre-parsed url-encoded form, not the raw upload.

**auth.session_middleware(opts)**. Session cookie authentication.
- `opts.name`. Session cookie name (default: `"hull_session"`;
  `cookie_name` / JS `cookieName` is an accepted alias)
- `opts.optional`. Continue without session (default: `false`)
- `opts.login_path`. Redirect here on failure instead of sending 401
- `opts.exclude_paths` / `excludePaths`. Paths this middleware skips: an
  exact path (`"/health"`) or a `"/prefix/*"` pattern.
- `opts.cookie_opts` / `cookieOpts`. Forwarded to `cookie.clear` when a
  stale cookie is cleared.
- Sets `req.ctx.session` and `req.ctx.session_id`.
- Returns `1` on auth failure (sends 401 or redirect), `0` on success.

**auth.jwt_middleware(opts)**. JWT Bearer token authentication.
- `opts.secret`. HMAC-SHA256 secret (required)
- `opts.optional`. Continue without token (default: `false`)
- `opts.require_exp` / `requireExp` (default `true`). A token without an
  `exp` claim is refused; pass `false` to accept non-expiring tokens.
  (Before audit 4 the default was `false`, so `jwt.sign` without `exp`
  minted a token the middleware honoured forever.)
- `opts.iss`, `opts.aud`, `opts.leeway`. Passed to `jwt.verify` (the
  required issuer, the required audience, clock skew in seconds).
- `opts.exclude_paths` / `excludePaths`. Paths this middleware skips: an
  exact path or a `"/prefix/*"` pattern.
- Reads `Authorization: Bearer <token>` header.
- Sets `req.ctx.user` (decoded payload).
- Returns `1` on auth failure (sends 401 + JSON), `0` on success.

**auth.login(req, res, user_data, opts)**. Creates session, sets cookie. Returns `session_id`. `opts.ttl`, when given, must be a positive number of seconds (it bounds both the cookie and the session); `0` or a negative value raises in both runtimes.
`opts.ttl` bounds both: the cookie's `Max-Age` and the session itself, which
slides by that ttl on every load rather than by the module TTL
(`session.create(data, { ttl })` stores a per-session ttl).

**auth.logout(req, res, opts)**. Destroys session, clears cookie.

**oauth**. OIDC / OAuth 2.0 Authorization Code flow with PKCE. Owns three
routes (`/auth/:provider/login`, `/auth/:provider/callback`, `/auth/logout`);
verifies ID token signatures against the IdP's JWKS (x5c → SPKI PEM via
`crypto.x509_pubkey_pem`); HMAC-signs the per-request state + nonce + PKCE
verifier into an HttpOnly cookie so the callback can't be replayed
cross-provider or by a CSRF.

- `oauth.init(opts)`. Call once at app startup. Required: `secret`
  (≥32 bytes; `state_secret` is an accepted alias), `providers = { name = {...}, ... }`. Optional: `state_cookie`,
  `state_ttl` / `jwks_ttl` (positive numbers of seconds; anything else raises -
  audit 44), `find_user(provider, claims) -> user` (required when
  `on_login` is set), `on_login(req, res, user, ctx) -> path?` (signature
  matches `hull/web/auth-flows` so a single `session.login_handler(cookie)`
  wires both; `ctx = { provider, claims, tokens }` exposes OIDC-specific
  data for callers that need it), `on_logout(req, res) -> path?`.
- `oauth.routes(app)`. Mounts the three routes on the given app.
- **Key `find_user` on the issuer and subject, never on `email`.** An email
  claim is not unique across IdPs or tenants (a multi-tenant Microsoft app
  sees every tenant's users, and each tenant's admin sets their addresses).
  Use `(claims.iss, claims.sub)`; for Microsoft `(claims.tid, claims.sub)` or
  `claims.oid`.
- `/auth/logout` provenance: `Sec-Fetch-Site` must be `same-origin` or
  `none` (`same-site` and `cross-site` answer 403); without it `Origin` or
  `Referer` must name the request's host or `base_url`. A header-less
  **POST** passes (a non-browser client); a header-less **GET** is refused,
  since an `<img>` or a `rel=noreferrer` link on another site sends no
  header at all. Log out with a POST, or a link on the app's own pages.
- Provider config. Either `preset = "google" | "microsoft"` (plus
  `client_id`, optional `client_secret`, `scopes`, `tenant` for Microsoft:
  `common` accepts any tenant's issuer, `consumers` only the personal-
  account tenant's, `organizations` any tenant but that one, a GUID or
  domain only its own; under `common` / `organizations` the token's `iss`
  must also be the issuer of its own `tid` claim -
  `https://login.microsoftonline.com/<tid>/v2.0` - and a token without `tid`
  is refused)
  or fully-explicit `{ authorization_endpoint, token_endpoint, jwks_uri,
  issuer, client_id, client_secret?, scopes? }`.
- Allowed signing algs: `RS256 / RS384 / RS512 / PS256 / ES256 / ES384`
  (HS256 excluded - OIDC IdPs don't sign ID tokens with HMAC).
- App must declare `hull/web/middleware/oauth@1` in `manifest.modules` plus
  add the IdP host (e.g. `accounts.google.com`, `login.microsoftonline.com`)
  to `manifest.hosts`.
- JS API: same shape with camelCase keys (`secret`, alias `stateSecret`;
  `clientId`, `clientSecret`, `findUser`, `onLogin`, `onLogout`).
- See `tests/fixtures/oauth_client_lua/app.lua` for a complete worked
  example, exercised end-to-end against a Python mock IdP via
  `tests/e2e_oauth.sh`.

**totp**. RFC 6238 Time-based One-Time Password 2FA. Composes with
the existing `auth` + `session` modules - after password verify, the
app sets `req.ctx.session.pending_2fa = true`; this module's
middleware gates sensitive routes until a valid TOTP code (or recovery
code) is presented. Algorithm is fixed at HMAC-SHA1 (RFC 6238 default,
what every mainstream authenticator app - Google Authenticator,
Authy, 1Password - supports).

- `totp.init(opts)`. Required at app startup. Creates `_hull_totp` +
  `_hull_totp_recovery` tables.
  - `opts.issuer` (default `"Hull"`) - label shown in authenticator.
  - `opts.digits` (default `6`; also accepts `8`).
  - `opts.period` (default `30s`, RFC default). Applies to new enrolments;
    an existing one keeps the period it was enrolled with.
  - `opts.window` (default `±1` step → ~90s clock-skew tolerance).
  - `opts.recovery_codes` (default `10`).
  - `opts.max_failed_attempts` (default `5`), `opts.lockout_duration`
    (default `900`s), `opts.max_lockout_duration` (default `86400`s): every
    `max_failed_attempts` wrong codes lock the user out, each lockout twice
    as long as the last, up to the cap (`0` = no escalation, in both
    runtimes; anything but a finite number >= 0 makes `init` raise, audit
    26). A successful verify or a confirmed (re-)enrolment resets
    it. `opts.on_lockout(user_id, locked_until, n)` (`onLockout`) is
    called when a lockout starts, so the app can tell the user: someone
    holding the password can otherwise keep them out of TOTP and recovery
    codes without notice.
  - `opts.encryption_key` - optional 32-byte string. When set,
    secrets are NaCl-secretbox-encrypted at rest with a fresh nonce
    per enrollment. Caller manages the key (env, fs.read, etc.).
    Each sealed secret is bound to its account (sealbox context
    `{"totp", user_id}`, audit 15), so a secret copied into another
    account's row does not open there. Rows sealed before, without that
    binding, still open and are re-sealed bound on the account's next
    successful verify or by `totp.rekey()`.
  - `opts.allow_unbound_secrets` (`allowUnboundSecrets`, default `true`).
    An unbound secret (sealed before audit 15) opens for ANY account, so
    whoever can write `_hull_totp` could copy their own into another
    account's row, and the next verify would seal it bound to that account
    for good. Set it `false` once `totp.rekey_status().unbound`
    (`rekeyStatus().unbound`) is `0` - every old row re-sealed by
    `totp.rekey()` or the user's next verify; unbound secrets are then
    refused (audit 16). A non-boolean makes `init` raise. A legacy v1
    row (pre-versioning, read through `legacy_key_version` - which the
    `encryption_key` shorthand always sets) is unbound too, so it follows
    the same rule, and `rekey_status().unbound` counts it. A secret opened
    without its account binding (unbound v2 or v1) must be the 20 bytes
    `enroll` makes and not another account's bound frame: a v2 blob with
    its version prefix stripped read as v1 and opened to its owner's frame,
    which then became the victim account's secret (audit 26).
  - `opts.allow_plaintext_secrets` (`allowPlaintextSecrets`, default
    `true`). With encryption keys configured, a row stored in plaintext
    (`encrypted = 0`: enrolled before encryption was turned on - or written
    by someone with access to `_hull_totp`, with a secret whose codes they
    can compute) still verifies, and that verify seals it bound to the
    account. Set it `false` once `totp.rekey_status().plaintext`
    (`rekeyStatus().plaintext`) is `0` (after `totp.rekey()`); plaintext
    rows are then refused (audit 22). A non-boolean makes `init` raise.
  - `opts.lockout_duration_per_ip` (`lockoutDurationPerIp`) must be a
    positive number of seconds; anything else (a string, `0`, NaN) makes
    `init` raise (audit 15). With a `req`, `verify` also counts wrong codes
    per client IP (`max_failed_attempts_per_ip`, default `20`). A
    successful verify takes only that user's own failures from the IP back
    out of the count (audit 28; the shares live in
    `_hull_totp_attempts_by_ip_user`) - other accounts' failures stay
    (audit 26: one IP spread wrong codes over many accounts and reset its
    count by verifying its own), so typos from many users behind one proxy
    or NAT do not add up to a lockout. Failures more than
    `lockout_duration_per_ip` apart start the count again.
  - `opts.pending_ttl` (`pendingTtl`, default `3600`s) - how long an
    unconfirmed enrolment stays valid. A number (`<= 0` disables it, with
    a warning) or `false`; anything else (a string, NaN, infinity) makes
    `init` raise (audit 26: a string never expired).
- `totp.enroll(user_id)` → `{ secret_base32, otpauth_url, qr_svg,
  recovery_codes }`. Recovery codes are returned ONCE, as 16 characters
  (`ABCD-EFGH-JKMN-PQRS`, 31-letter no-confusables alphabet, ~77 bits); only
  a salted HMAC-SHA256 of each persists (`rch1$<salt hex>$<mac hex>`, the
  same format in Lua and JS, compared in constant time). They are random,
  not chosen by a person, so no slow KDF is needed: enrolment costs ~6% of
  a default run budget (it was ~60% with PBKDF2-100k per code, audit-lua
  M1). Codes minted before that (12 characters, stored as PBKDF2 hashes)
  still verify, once, until used or replaced by a re-enrolment; verify and
  normalisation accept either length. Re-enrolling overwrites - intentional, it's the
  recovery path when both authenticator and codes are lost.
- `totp.confirm(user_id, code)` → bool. Pairs the authenticator;
  flips the row's `confirmed` flag.
- **Require recent re-authentication before `totp.enroll` / `totp.confirm`
  (and `totp.disable`).** Neither checks who is asking: they act on the
  `user_id` the app passes. Behind a session alone, a hijacked session (a
  stolen cookie, an unattended browser) could enroll an authenticator of its
  own, replacing the owner's secret and recovery codes, and lock the owner out
  of their second factor. Gate these routes on a fresh password (or current
  TOTP code) check within the last few minutes, not just a signed-in session
  (audit 23).
- `totp.verify(user_id, code)` → bool. Bare boolean for the common
  `if not totp.verify(...) then deny() end` shape; matches JS. Use
  `totp.verify_with_kind(user_id, code)` → `(ok, "totp"|"recovery"|nil)`
  when you need the kind for audit metadata. TOTP path first;
  replay-protected via `last_used_step` (atomic compare-and-set in
  the UPDATE WHERE). Recovery-code path scans unused rows; consumed
  codes get `used_at` stamped.
- `totp.disable(user_id)` - deletes secret + recovery codes.
- `totp.enrolled(user_id)` → bool. Confirmed enrollment check.
- `totp.rekey()` → `{ scanned, rekeyed, failed }` re-seals every row under
  the current key (and bound to its account). `totp.rekey_status()`
  (`rekeyStatus()`) → `{ total, unbound, plaintext, [key_version] = count }` without
  writing; `unbound` counts the rows still sealed without their account
  (audit 16), whether or not `allow_unbound_secrets` lets them open;
  `plaintext` the rows stored with `encrypted = 0` (audit 22).
- A user id is a non-empty string or an integer (a JS safe integer or
  bigint); an integral float within 2^53 (`42.0`, from a REAL column or
  arithmetic) is that integer in both runtimes (audit 16: Lua refused it,
  so a user enrolled as `42` could not verify as `42.0`).
- Login-time 2FA gating happens via `hull/web/auth-flows`
  (enable_totp + user_totp_enrolled + totp_verify callbacks). There
  is no `totp.middleware` / `pending_2fa` mechanism - the auth-flows
  envelope path is the single supported way.
- JS API mirrors the Lua surface with camelCase
  (`verifyWithKind` / `secretBase32` / `otpauthUrl` / `qrSvg` /
  `recoveryCodes` in the enroll return).
- Local-first note: TOTP needs no network at verify time (works
  air-gapped). Clock skew matters more off-cloud - raise `opts.window`
  on devices without NTP.

**auth-flows**. Transactional auth-flow recipes. Bundle of routes that
cover registration / email-verify / login / password-reset / magic-link
/ email-change. The module owns the auth-internal bookkeeping tables
(`_hull_auth_used_tokens`, `_hull_auth_pending_email_changes`) but
does NOT own the users table - the app provides `user_*` callbacks so
existing user models drop in. Optional TOTP composition wedges a 2FA
verify step between successful first-factor auth and `on_login` when
`enable_totp = true` is set (see below).

- `authflows.init(opts)`. Required at app startup. Validates all
  callbacks up front + creates internal tables.
  - `opts.secret` (≥32 bytes; `state_secret` is an accepted alias). HMAC
    key for the signed tokens.
  - `opts.email_send(to, subject, html, text)`. App-provided.
  - `opts.templates = { welcome, magic_link, password_reset, email_change,
    email_change_notify? }`. Each is `function(ctx) → { subject, html?, text? }`.
    `welcome` also carries the verify link (registration and verify resend);
    `email_change_notify` is optional and goes to the old address.
  - `opts.user_*` callbacks (find_by_email, get, create, set_password,
    set_email, set_email_verified). All required; missing ones are
    reported together at init time. **Shortcut:** pass
    `opts.users = authflows.standard_users({ table = "users" })`
    to bulk-fill all six against the standard schema in one line;
    any explicit `opts.user_X` still overrides. The adapter is
    DB-backend-agnostic (works on whatever backend `hull/db` is
    wired to). Apps with a custom schema either pass the 6
    callbacks directly or post-process the adapter table.
    **The adapter runs on a declared internal connection** (audit 15):
    it reads and writes the users table through `databases.internal`
    when the manifest declares one (the same connection as the
    `_hull_*` tables), and through the default connection otherwise -
    never Hull's own internal database file, which holds only `_hull_*`
    tables. So
    with `databases.internal` declared, the users table must live in the
    internal database - or pass the six `user_*` callbacks yourself,
    querying `db.default()` (`require("hull.db").default()`).
    `user_find_by_email` must return `password_hash` (login and the
    verify step read the hash through it); `user_get` need not, and an
    account whose hash cannot be read that way is treated as having a
    password (the verify step is shown, never skipped).
    `email_verified` is a boolean; `0` / `1` from a raw row are read as
    false / true in both runtimes. Anything else (a string `"0"` /
    `"1"` / `"true"` from a TEXT column) reads as NOT verified in both
    (and an email-change confirm logs a warning and records the old
    address's state as unknown: held for the undo, restored unverified).
    **`user_find_by_email` must fold no more than ASCII case** (audit 12):
    return an account only when its stored address equals the address
    asked for after ASCII letters are lowercased (`Alice@x` = `alice@x`),
    every other byte compared exactly. A lookup that folds accents or
    Unicode - a MySQL `utf8mb4_0900_ai_ci` column matches `josé@x` to
    `jose@x`, a Unicode casefold or Postgres `citext` with a non-C
    collation folds `ſ` to `s` - answers logins and token requests typed
    as somebody else's look-alike (IDN) address. `standard_users` stores
    addresses ASCII-lowercased and filters its SQL match down to the row
    whose address is equal after ASCII lowercasing, whatever the column's
    collation; rows stored with ASCII capitals before this rule are still
    found (a `LOWER(email)` fallback when the indexed lookup misses). To
    normalize existing rows once: `UPDATE users SET email = LOWER(email)`
    (on MySQL / Postgres check first that it lowercases only ASCII for
    your data, or do it in app code with an ASCII-only lowercase).
    **Token mails go to the stored address** (audit 12): a password reset,
    magic link or verify resend - from the routes or from
    `send_password_reset` / `send_magic_link` - is mailed to the account's
    stored `email`, and issued at all only when the typed address is that
    address (the domain may differ in ASCII case; anything else - another
    case in the local part, an accent, an IDN spelling - gets the usual
    `{ok:true}` and no mail). It used to be mailed to the address typed:
    with a folding lookup, whoever read the lookalike mailbox received a
    token for the account it was matched to.
  - `opts.on_login(req, res, user)` / `opts.on_logout(req, res)`. App
    issues its own session (cookie, JWT, whatever) here. Module is
    session-agnostic. **Shortcut:** wire
    `opts.on_login = session.login_handler(cookie)` and
    `opts.on_logout = session.logout_handler(cookie)` to get
    session creation + session-fixation defense + Set-Cookie + JSON
    response in one line each. The same factories work for OAuth
    after the find_user split (below).
  - `opts.require_verified_email` (default `true`). Block login until
    email is verified. Opt-out for apps that gate per-route on the
    `email_verified` flag instead. Opting out REQUIRES
    `opts.on_password_reset` (init raises without it): unverified
    accounts can then sign in, so a pre-registrant can hold a session
    when the address owner sets the password at verification, and the
    app's `on_password_reset` (e.g. `session.destroy_all(user.id)`) is
    the only place those sessions can be revoked. Pass a no-op function
    if the app keeps no sessions.
  - `opts.magic_link_auto_signup` (default `false`). Silent no-op
    when magic-link is requested for an unknown email (enumeration-
    safe). Opt-in to auto-create a passwordless user instead - after
    the response, as `/register` creates accounts (the lookup is
    repeated there, and a `user_get` that cannot resolve the new id is
    logged).
  - `opts.enumeration_safe` (default `true`). Register / reset /
    magic-link return identical success shapes regardless of whether
    the email exists. Email-change answers a target address that is
    already taken with 409 `email already in use` (a UX choice): only to
    a signed-in user who re-entered their password, and only after the
    account's email-change request limit, so it cannot be used to probe
    addresses in bulk (audit 33).
  - `opts.verify_ttl` (86400s), `opts.reset_ttl` (3600s),
    `opts.magic_link_ttl` (600s), `opts.email_change_ttl` (86400s).
    These, `totp_pending_ttl`, `max_failed_logins`,
    `max_failed_logins_per_account` and `lockout_duration` must be
    whole numbers above zero (audit 14): `init` raises otherwise (a `0`
    count locked every address out after two tries in Lua and fell back
    to the default in JS; NaN turned the lockout off).
  - `opts.prefix` (default `"/auth"`).
  - `opts.cleanup` (default on) / `opts.cleanup_at` (`cleanupAt`, an
    `"HH:MM"` string, default `"03:00"`): init prunes expired consumed
    tokens, pending email changes and stale lockout rows once and then
    daily through `app.daily`; `cleanup = false` opts out, and
    `auth_flows.cleanup()` (`authFlows.cleanup()`) runs the same prune from
    your own scheduler (audit 44: the lockout rows `/login` writes for
    unknown addresses were never pruned).
  - Emailed links need an origin: `opts.public_origin` (one canonical
    URL), or `opts.trusted_hosts` (the request's Host must match an entry
    exactly, ASCII case aside - audit 44; the link is built from that entry, never from the request,
    so a bare host gives a link without a port and an entry
    `"host:port"` - which matches a request on that port only - gives
    that port), or `opts.trust_request_host = true` (dev / tests only:
    the request's host and port as sent).
  - `opts.enable_totp` (default `false`). Opt in to TOTP-as-second-
    factor on successful password login OR magic-link click. Requires
    `opts.user_totp_enrolled(user_id) -> boolean`,
    `opts.totp_verify(user, code) -> boolean` and (audit 12; init raises
    without it) `opts.totp_disable(user_id)` (`totpDisable`, typically
    `totp.disable`), which removes a second factor a pre-registrant or the
    maker of an undone email change enrolled. Apps typically delegate
    to `hull/web/middleware/totp` from these two callbacks; the
    recovery-code path flows transparently because `totp.verify`
    accepts both 6-digit and recovery codes.
  - `opts.totp_pending_ttl` (default `300`). Lifetime of the pending-
    2FA token issued between first-factor success and `/totp-verify`.
    The token carries the first factor, so `on_login` receives
    `factors = "magic_link+totp"` for a magic-link sign-in and
    `"password+totp"` for a password one (audit 14: both were recorded
    as `"password+totp"`).
  - `opts.totp_pending_redirect`. When set, magic-link sign-ins (the
    page's form POST) that require 2FA redirect to
    `<redirect>?token=<totp_token>` instead of rendering the module's
    default minimal HTML form. `/login`, and a JSON magic-link POST,
    always respond with JSON
    `{ ok: true, pending_2fa: true, totp_token: "…" }`.
  - **Hardening options** (all opt-in via init):
    - `opts.max_failed_logins` (default `5`) + `opts.lockout_duration`
      (default `900` = 15 min). After N consecutive failed-password
      attempts **from one client IP**, that (account, IP) pair trips a
      `locked_until` window in `_hull_auth_login_attempts`; login then
      fails during the window regardless of whether the submitted
      password is right (the same 401 as a wrong password, so the lock
      does not reveal that the account exists). Keyed on the account
      alone, five wrong passwords from anywhere locked anyone out.
      `opts.max_failed_logins_per_account` (default `50`;
      `maxFailedLoginsPerAccount` in JS) is a second, account-wide count
      that still stops a brute force spread over many addresses. The
      client IP honours `trust_proxy`. Counters clear on successful login
      (that address and the account-wide one) or `password-reset/confirm`
      (all of them). A `/login` for an address no account has is counted
      the same way, under an internal key derived from the address (a
      SHA-256 of its ASCII-lowercased form): the same reads and writes as a
      known address, so response time does not reveal which addresses are
      registered, and an unknown address is throttled like a known one.
      These rows are never returned to the app and age out with the rest.
    - Registration, verify-resend, magic-link and password-reset requests
      issue their token and send their email **after** the response, on the
      event loop: those steps happen only for some addresses, so doing them
      inline let response time say whether an account exists. A failing
      `email_send` is logged instead of failing the request - in JS also an
      async one (a rejected Promise from `emailSend`). The deferred work
      runs as a detached task (the stdlib-internal Lua `hull._task` / JS
      `hull:_task`) that belongs to no request, so it never holds the
      response - also when the handler waited first (`/register` with
      `check_pwned_passwords`, which waits on HIBP).
      It never runs inside the request's transaction: the task fires on a
      loop turn after the handler - and a `db.batch` / `transaction.run` the
      app mounted the routes under - has ended, so it is neither part of
      that transaction nor rolled back with it. (Before the Lua
      `hull._task`, a Lua route under a transaction answered 500: its task
      could not wait its way out of the open transaction.)
    - `opts.check_pwned_passwords` (default `false`). Routes
      register + password-reset-confirm through `hull/web/pwned`
      (HIBP k-anonymity). Apps must add `api.pwnedpasswords.com`
      to `manifest.hosts`: a hosts list that does not admit the
      endpoint raises (500), it is not taken for an outage. Fail-open
      on HIBP outage. Tests can override the endpoint via
      `opts.pwned_endpoint`.
    - **Starting an email change takes the current password**
      (`POST /email-change {new_email, password}`; a wrong one is a 401
      that counts toward the login lockout). A session alone is not
      enough: whoever stole one would move the account to an address
      they read, confirm it in seconds, and keep the account through a
      password reset there. `opts.email_change_reauth(req, user) -> true`
      (`emailChangeReauth`) replaces the password for an app with its own
      proof of a recent sign-in, and is the way for passwordless
      accounts.
    - **Email-change notify+revoke** activates implicitly when the
      app provides a `templates.email_change_notify` template, and then
      REQUIRES `opts.on_password_reset` (audit 12; init raises without it -
      the undo revokes the account's sessions through it; pass a no-op
      function if the app keeps no sessions). A
      revoke link is sent to the OLD address on every email-change
      request, bound to that request (a link from an earlier change
      does nothing to a later one). The notice is the only carrier of the
      undo link, so it cannot be suppressed (audit 12): it is not subject
      to the per-recipient `email_rate_limit` (three anonymous magic-link or
      reset requests for the old address used to fill it, and the notice
      was dropped silently), it is sent before the confirm mail, and when it
      cannot be sent - `email_send` throws, returns `false` or (JS) returns a
      Promise that rejects, which is awaited; the template fails; the account
      has no address - the change is not started: no pending row is left and
      the request answers 503 (`{error = "could not notify the current
      address; email change not started"}`). The confirm mail to the new
      address is held to the same rule (audit 14): an async `emailSend` is
      awaited, and when it cannot be sent no pending row is left and the
      request answers 503 (`{error = "could not send the confirmation to the
      new address; email change not started"}`). Unlike the notice it is
      rate limited, since it goes to an address the requester picks (audit
      16): the new address's per-recipient `email_rate_limit` bucket, and
      the account's own bucket of email-change requests (same limit and
      window; revoking a pending change does not reset it, so request /
      revoke / repeat cannot mail an address without end), are checked
      before anything is stored or sent. Refused, nothing is pending, no
      notice goes out, and the request answers 429 with `Retry-After`
      (`{error = "too many email change requests; try again later"}`).
      `email_rate_limit = false` turns both off; otherwise it is
      `{ limit, window }` (`emailRateLimit` in JS), whole numbers above zero
      (defaults 3 and 900 s), and `init` refuses anything else - `0` used to
      drop every mail in Lua and mean the default in JS (audit 20). A revoke that lands while the change is
      being confirmed (between the confirm's row write and its address
      switch) wins: the confirm sees the row undone after the switch, puts
      the old address back and answers 409. Clicking it (and submitting the
      page it opens, `/email-change/revoke?token=…`) cancels the change
      while it is pending, and **after it was confirmed restores the old
      address** (the row keeps it until the link expires,
      `email_change_ttl` after the request; a reset or verify does not
      drop a confirmed change). Either way every session of the account
      is revoked through `on_password_reset`. Reset and magic links are
      bound to the address, so those sent to the new one stop working
      when it is restored. While a confirmed change can still be revoked,
      a new change answers 409. Without the template a confirmed change
      is final.
      **Undoing a confirmed change** (the change most likely came from
      someone who knows the password) also:
      - restores the old address's verified state as it was when the
        change was confirmed - an address that was not verified stays
        unverified (it may be a pre-registrant's), and the owner's password
        reset then verifies it the way a `new_password` verify does,
        dropping what a pre-registrant attached;
      - makes the password unusable (a random one) and clears the lockout
        rows: the owner sets a new password with a reset mailed to the
        restored address (JSON answers `{ok, restored, password_reset_required}`);
      - keeps the row, marked undone, for `email_change_ttl`: a new change
        meanwhile answers 409 ("email changes are paused...").
      - removes the second factor through `opts.totp_disable(user_id)`
        (`totpDisable`, typically `totp.disable`) when configured (audit
        10): one the thief enrolled during the window would otherwise lock
        the owner out after the reset. The module cannot tell it from the
        owner's own, so the owner re-enrols. Without the hook an app that
        uses TOTP removes it in `on_password_reset`, which the undo runs.
      If the old address has been taken by another account meanwhile (an
      account the app created itself - the module's own paths keep off it,
      below), the undo answers 409 and cannot restore it, but still makes
      the password unusable, clears the lockout rows, marks the row undone
      (new changes paused) and revokes every session (audit 10), so whoever
      made the change cannot sign straight back in and move the account
      again. Since audit 11 it also removes the second factor
      (`totp_disable`), and **self-service recovery of the account is
      locked**: no password reset or magic link is issued for it
      (`/password-reset/request`, `/magic-link`, `send_password_reset`,
      `send_magic_link` stay silent), one issued earlier is refused, and
      email changes are paused - the account's address is still the one the
      change set, so a reset mailed there handed the account back. Since
      audit 12 the lock **does not expire** and the cleanup does not reap it
      (it used to lapse after `email_change_ttl`, handing the account back
      then): the log line names the account; an operator restores it by
      hand (its address and password) and then calls
      `authflows.unlock_recovery(user_id)` (`unlockRecovery`), which returns
      `true` when it cleared a lock. The undo writes the lock (or the undone
      mark) **before** it touches the account - a failure part way leaves
      the lock in place - and runs `on_password_reset` before `totp_disable`
      (an async `totpDisable` no longer delays the session revocation). A
      restore that the database refuses (an app lookup that folds less than
      its unique index) is treated as an address in use: the lock, not a
      half-done undo.
      **What the undo cannot protect.** An old address that was not
      verified when the change was confirmed is not reserved (below), so
      another account may take it before the undo, which then locks
      recovery instead of restoring. And a change confirmed by someone who
      reads both mailboxes cannot be told from the owner's own.
    - **While a confirmed change can still be undone, its old address is
      reserved** for the undo (audit 10): `/register` answers its usual
      `{ok:true}` but creates no account (and mails nothing), magic-link
      auto-signup (and `send_magic_link`) creates none, and another
      account's email change to it - its request or its confirm - answers
      409 as for an address in use. The address is compared
      case-insensitively (a superset of the ASCII-case match `user_find_by_email`
      must make, so every account the undo can find holding the address is
      one the reservation kept the module's own paths from creating). Before, registering the vacated address took it,
      and the undo then had nothing to restore to: the thief kept the
      account. Only an address that was **verified** when the change was
      confirmed is reserved (audit 11): an unverified one may be anybody's,
      and holding it let its registrant keep the real owner from
      registering it (and learn the account had moved). An address whose
      verified state could not be read (`email_verified` not a boolean or
      number) is held (audit 12). The confirmed row is
      written before the address is switched, so another instance cannot
      claim the address in between. **An app that creates accounts or changes
      addresses itself** checks `authflows.email_reserved(email)`
      (`emailReserved`) and treats a `true` as an address in use.
    - An email-change confirm whose new address another account has taken
      since the request answers 409 and leaves the link usable.
    - The confirm and the revoke change the pending row only while it is
      still the state they read (audit 12): their writes are keyed on the
      change's token hash and pending / confirmed state and checked by row
      count, so a revoke landing on another instance between a confirm's
      check and its write stops the confirm (400), and a revoke whose
      pending change was confirmed meanwhile undoes the confirmed change. A
      confirm whose address switch (`user_set_email`) fails deletes the row
      rather than putting it back to pending - its link is already consumed.
    - A pending-2FA token (`totp_token`) is bound to the password and
      address the first factor was checked against, as a reset token is: a
      password reset or an undone email change voids it (400).
    - `/register` creates the account (`user_create` + `user_get`) after the
      response too, with the welcome mail, so a new address costs no more
      response time than an existing one. A `user_get` that cannot resolve
      the new id is logged instead of a 500. The deferred work runs inline
      only where there is no event loop to defer onto (an in-process test
      harness); any other failure to defer it is logged and the work dropped
      (audit 11) - running it inline would answer at the speed the deferral
      exists to hide.
    - The lockout and pending-email-change rows are keyed by the text form
      of the user id (`hull.web._request.user_id`, as session, totp and rbac
      key theirs): an INTEGER primary key used to reach MySQL as a number,
      which compared the VARCHAR column numerically and let one account-wide
      lookup hit every per-IP row.
    - `opts.sign_in_log` (default `false`). Routes every login /
      password-reset-completed / email-changed / email-change-
      revoked into `hull/web/middleware/audit-log` so apps can
      surface a per-user device list, recent events, and "you
      signed in from a new device" UX. Requires
      `hull/web/middleware/audit-log` to be in scope (it's a
      transitive dep of auth-flows so the resolver auto-admits).
    - `opts.on_new_device(req, res, user)` (optional). Fires
      from inside the login path when `audit_log.is_new_device`
      returns true for this user + request fingerprint. App
      typically sends a "you signed in from a new device" email.
    - `opts.on_password_reset(req, res, user)` (optional). Fires
      after a successful `password-reset/confirm` updates the
      hash, after a verify with `new_password`, and after an email change
      is revoked from the old address. May be async in JS
      (it is awaited; a throw or rejection is logged). Recommended implementation:
      `function(req, res, user) session.destroy_all(user.id) end`
      - revokes every existing session because a reset is the
      standard recovery move after a suspected compromise.
- `authflows.routes(app)`. Mounts the routes under `prefix`:
  POST `/register`, GET + POST `/verify`, POST `/verify/resend`,
  POST `/login`, POST `/logout`, POST `/magic-link`,
  GET + POST `/magic-link/consume`, POST `/password-reset/request`,
  POST `/password-reset/confirm`, POST `/email-change`,
  GET + POST `/email-change/confirm`, GET + POST `/email-change/revoke`,
  POST `/totp-verify` (404s when `enable_totp` is off).
  **A mailed single-use link is consumed by POST, never by GET.** Mail
  scanners prefetch every link: a GET that consumed a magic link signed
  the scanner in (the user's own click then answered "replayed"), and one
  that consumed an email-change confirm or revoke link changed or
  cancelled the change with nobody reading it. The GET of
  `/magic-link/consume`, `/email-change/confirm` and `/email-change/revoke`
  checks the token without using it and renders a one-button page (no
  script; `secure_html` headers) whose form POSTs `token` back to the
  same path; a JSON client POSTs `{token}` itself and gets JSON back. A
  confirmed email change answers like `/verify` (a 303 to
  `verify_redirect`, or `{ok, redirect}` for JSON). An app with a
  global CSRF middleware must exempt these POSTs, as it does `/verify`.
  **Cross-site requests are refused (login CSRF).** Every POST that signs
  a browser in or changes the account - `/login`, `/totp-verify`,
  `/magic-link/consume`, `/verify`, `/password-reset/confirm`,
  `/email-change` and its `/confirm` and `/revoke` - answers 403
  (`{error = "forbidden: cross-site request"}`) unless it comes from the
  app's own pages: an attacker page that auto-submits a form with the
  ATTACKER's credentials would sign the victim in to the attacker's
  account (and the CSRF middleware passes a request with no session).
  `Sec-Fetch-Site` must be `same-origin` or `none` - `cross-site` and
  `same-site` (a sibling subdomain) are refused. Without that header
  `Origin`, or failing it `Referer`, must name the app: `public_origin`,
  a `trusted_hosts` entry, or the request's own Host. With no provenance
  header at all the client is not a browser and only a JSON body is taken
  (`Content-Type` whose essence is `application/json`, and a body that
  parses as JSON): a cross-site form cannot send that type without a CORS
  preflight. `/logout` refuses cross-site / same-site / a foreign Origin
  the same way but lets a header-less client through.
  `/verify/resend` is enumeration-safe - always returns `{ok:true}`
  whether the user exists, is unverified, or is already verified.
  Apps SHOULD rate-limit it (per-email key) to bound mail volume.
  **Email verification is two steps, and the owner always chooses.**
  Anyone can register any address and choose its password, so a click on
  the welcome (or resend) link proves only that the clicker reads the
  mailbox. `GET /verify?token=` never consumes the token - mail scanners
  (Safe Links, Proofpoint, Mimecast) prefetch every link - and renders a
  small form (no script; `secure_html` headers), or redirects to
  `opts.verify_form_redirect` (`verifyFormRedirect`) with `?token=`
  appended so the app renders its own. The form, or the app's page, POSTs
  to `/verify` (form-encoded or JSON; JSON gets JSON back, a form gets a
  303 to `verify_redirect` or the page again):
  - `{token, password}`: the password must match the account's. On a
    match the address is verified and the password kept. A wrong one is a
    401 (`{error, new_password_allowed: true}`) that leaves the token
    usable and counts toward the login lockout (the same 401 while the
    account is locked), so this is no better a password oracle than
    `/login`.
  - `{token, new_password}` (length + pwned rules as `/register`): proves
    the mailbox only, so the password is replaced and everything a
    pre-registrant could have attached goes with it - a pending email
    change, the lockout rows, a TOTP enrolment (through
    `opts.totp_disable(user_id)`, typically `totp.disable`; without the
    hook an existing enrolment is only logged and `on_password_reset` must
    remove it), and sessions (`on_password_reset`). Verified is set last.
  A verify link is bound to the address it was mailed to, as magic and
  reset links are: once the account's email changes, a link still in the
  old mailbox is refused like an invalid token (audit 25).
  An already-verified account just consumes the token. A magic link to an
  unverified account that has a password shows the same verify step
  instead of signing in (a passwordless account is simply verified), and
  a password reset of an unverified account verifies it the same way as
  `new_password` does. Nothing is replaced silently. A password reset
  also drops a pending (unconfirmed) email change, and an email-change
  confirm link must be the pending change's latest one. `standard_users` refuses a
  `_hull_*` table name. Addresses must be a single address: one `@`, none
  of `, ; < > " ( )` or whitespace.
- `authflows.send_verify_email(user, url_prefix)`,
  `authflows.send_password_reset(email, url_prefix)`,
  `authflows.send_magic_link(email, url_prefix)`. Standalone helpers
  for admin/programmatic triggers (resend, etc.). The last two mail the
  account's stored address, and only when `email` is it (audit 12).
- `authflows.email_reserved(email)` (`emailReserved`) - see above.
- `authflows.unlock_recovery(user_id)` (`unlockRecovery`) - clears the
  recovery lock of an undo that could not restore (see above).
- Token format: `base64url(JSON{sub, action, exp, nonce}) "." hmac_hex`.
  Signature framing comes from `hull/crypto/envelope` (shared with
  the OAuth state cookie); auth-flows layers single-use enforcement
  via `_hull_auth_used_tokens` (sha256 of full token as PK, atomic
  INSERT OR IGNORE → 0 rowcount = replay) plus action-tag + expiry
  checks. The TOTP-pending flow uses the underlying envelope.verify
  directly so the token stays usable across retry-on-typo attempts
  and is only burned on a successful code verify.
- JS API: camelCase keys (`secret`, with `stateSecret` as an alias; `emailSend`, `userFindByEmail`,
  `onLogin`, `magicLinkAutoSignup`, `requireVerifiedEmail`, `enableTotp`,
  `userTotpEnrolled`, `totpVerify`, `totpPendingTtl`, `totpPendingRedirect`,
  `verifyFormRedirect`, `totpDisable`). The `user*` lookups, `totpVerify` and
  `userTotpEnrolled` must answer synchronously (a Promise is a 500 / fails
  closed), and so must `userCreate`, `userSetPassword`, `userSetEmail` and
  `userSetEmailVerified` (their result was neither awaited nor checked, so
  an async setter let a reset answer ok before its write); `onLogin`,
  `onPasswordReset` and `totpDisable` may be async and are awaited.
  `totp.verify(userId, code)` returns a bare boolean (the historical
  `[ok, kind]` tuple lives behind `totp.verifyWithKind` now - see
  the TOTP section), so a `totpVerify: (user, code) => totp.verify(
  user.id, code)` delegate is safe by default.
- **Upgrading (audit 9).** `init` adds an `old_verified INTEGER` column to
  `_hull_auth_pending_email_changes` (as it added `old_email` /
  `confirmed_at`; a concurrent ALTER by another instance is tolerated). A
  confirmed change recorded before the upgrade has no `old_verified`: undone,
  its old address is restored unverified (fail closed) and the owner's reset
  verifies it. An undone change now leaves a row behind (token_hash
  `"undone"`) until `email_change_ttl` passes. Lockout rows carry over (the
  column always stored the id's text; only the comparisons changed).
  Pending-2FA tokens issued before the
  upgrade carry no password binding and are refused: sign in again.
- **Upgrading (audit 12).** Behaviour changes:
  - `init` raises for `templates.email_change_notify` without
    `on_password_reset`, and for `enable_totp = true` without
    `totp_disable` (pass `totp.disable`).
  - Token mails go to the stored address and need the typed address to
    equal it after ASCII lowercasing; an app whose `user_find_by_email`
    folds further (accents, Unicode case) keeps working for users who type
    their address as stored or in another ASCII case, and silently mails
    nothing for any other spelling. Make the lookup fold no more than ASCII
    case. `standard_users` now stores addresses ASCII-lowercased and matches
    ASCII case only: `Alice@x` still logs in as `alice@x`, rows stored with
    capitals before the upgrade are still found, and an accent or Unicode
    variant no longer finds the account.
  - A recovery lock no longer expires: one written before the upgrade
    whose `email_change_ttl` had not passed stays until
    `unlock_recovery`; one already reaped is gone.
  - An email change whose notice cannot be sent answers 503 and starts
    nothing (it used to start, and the notice could be lost). Since audit
    14 the same holds for its confirm mail to the new address.
  - Rows already in `_hull_auth_pending_email_changes` carry over;
    `old_verified = 2` (unknown) is new and is held like `1`.
- Email-change flow re-verifies on the NEW address - old email stays
  active until the user clicks the link sent to the new one.

**session**. Server-side sessions backed by SQLite. Requires `session.init()` at startup.
- `session.init(opts)`. Creates `hull_sessions` table; runs PRAGMA-checked additive migrations (adds `user_id`, `ip`, `user_agent` columns for the device-management helpers). `opts.ttl` = lifetime in seconds (default: `86400`). A ttl - `opts.ttl`, `opts.absolute_ttl` (`absoluteTtl`, or `false` to turn the cap off) and the per-call `{ ttl }` of `create` / `load` / `update` - must be a positive, finite number in both runtimes; anything else (a string such as `"86400"`, `0`, NaN, infinity) raises (audit 15: JS concatenated a string onto the expiry, Lua coerced it, and an invalid `absolute_ttl` used to turn the cap off with a warning). `opts.trust_proxy` (JS `trustProxy`, default `false`): the client IP that `create(data, { req })` records is taken from the last `X-Forwarded-For` entry instead of the socket peer; set it only behind a proxy that writes that header.
- `session.create(data, opts?)` → 64-char hex session ID. `opts.req` lets it capture ip + ua + user_id columns at create time. `data.user_id` is auto-populated into the column.
- `session.load(session_id)` → data table or nil. Auto-extends expiry.
- `session.update(session_id, data)`. Updates session data. An id that is not a session id (64 lowercase hex characters, as `session.create` makes them) answers `false` without touching the database, as `session.destroy` does (audit 44).
- `session.destroy(session_id)`. Deletes session.
- `session.cleanup()` → count of deleted expired sessions.
- **Device management** - `session.list_for_user(user_id, current?)` → array of `{ref, current, created_at, last_accessed, ip, user_agent}` (JS `listForUser`). No row carries the session id, a bearer credential (audit 24): `ref` is the first 32 hex characters of `sha256(sid)` (the value the audit log records as `session_id`), and `current` is true for the caller's session, passed as its id or as the request (`req.ctx.session_id`); `session.destroy_ref(user_id, ref)` (`destroyRef`) signs out that one session, scoped to the user (0 or 1); `session.destroy_others(current_sid, user_id)` → "sign out everywhere else"; `session.destroy_all(user_id)` → "sign out everywhere" (used by auth-flows on password reset cascade).
- **Login/logout factories** - `session.login_handler(cookie, opts?)` returns a turnkey `on_login(req, res, user, ctx?)` callback that creates a session, sets the cookie, and responds. Defaults to session-fixation defense (`session.rotate(prior_sid, ...)`). `opts.name` (cookie name, default `"hull_session"` - same as `auth.session_middleware`), `opts.cookie_opts` (forwarded to `cookie.serialize`), `opts.extract_data(user) -> data`, `opts.respond(res, user, sid)`, `opts.rotate` (default `true`), `opts.audit_log` (module ref - when set, records a login event after the session is set; the row's `session_id` is the first 32 hex characters of `sha256(sid)`, never the session id itself, which is a bearer credential - audit 23), `opts.audit_kind` (default `"login"`), `opts.audit_metadata(user, ctx) -> table` (default derives `{ factors = ctx.factors }` for auth-flows or `{ factors = "oauth:" .. ctx.provider }` for oauth), `opts.on_new_device(req, res, user)` (requires `audit_log` - called before record when `audit_log.is_new_device` returns true). `session.logout_handler(cookie, opts?)` is the matching `on_logout`; since the clearing `Set-Cookie` would sign the victim out, it checks provenance as auth-flows' `POST /logout` does: `Sec-Fetch-Site` must be `same-origin` or `none` (`cross-site` and `same-site` answer 403), and without it `Origin` - or `Referer` - must name the request's own host (`X-Forwarded-Host` with `opts.trust_proxy`) or one of `opts.origins` (`{"https://app.example.com"}`), or its authority is in `opts.trusted_hosts` (`trustedHosts`; a bare host entry matches that host on its scheme's default port only, a non-default port needs a `"host:port"` entry - audit 24); a client sending none of these headers passes. The origins `auth-flows.init` was given (`public_origin`, `trusted_hosts`, and `trust_proxy` for `X-Forwarded-Host`) are trusted too, here and by oauth's logout (audit 10): auth-flows' `/logout` checks against them and then runs `on_logout`, and an app behind a proxy (Host the upstream name, Origin the public one) used to pass the first check and get 403 from this one. In JS both factories return what `respond` / an async `onNewDevice` returns, so an async callback is awaited. Same factories work for `hull/web/auth-flows` AND `hull/web/middleware/oauth` (the audit + new-device seam covers both for free).
- `session.rotate(old_sid, data, opts)` - destroy + recreate, session-fixation defense primitive. Used by `login_handler`; apps doing custom on_login can call it directly.

**The `on_login(req, res, user, ctx?)` contract.** Both `hull/web/auth-flows` and `hull/web/middleware/oauth` hand off through this single shape. Guarantees:
- `user` is the **app's** user object (whatever `find_user` / `standard_users` / a custom adapter produced). `user.id` MUST be a non-empty string - `session.login_handler` enforces it and throws otherwise. `user.email` is conventionally present but not required.
- `ctx` is `nil` for the simplest call sites, or a table carrying source-specific metadata. auth-flows passes `{ factors = "password" | "magic_link" | "password+totp" | "magic_link+totp" }`. oauth passes `{ provider, claims, tokens }` (the IdP claims + raw tokens, for apps that want to capture them).
- Returning a string overrides the post-login redirect target (oauth honors this; auth-flows uses the redirect from `login_redirect` opt).
- `on_logout(req, res)` is the matching shape - no `user` arg because the session row is the source of truth there.

**Audit-metadata scrub at the session.login_handler seam.** When `audit_log` is wired, the factory calls your `audit_metadata(user, ctx)` and then **strips** these keys from the result before passing it to `audit_log.record`: `tokens`, `token`, `access_token`, `refresh_token`, `id_token`, `claims`, `password`, `password_hash`, `pwhash`, `secret`. This is defense in depth - the **OAuth ctx already contains `claims` and `tokens`** (the raw IdP tokens), so a `audit_metadata = function(_,c) return c end` override would otherwise persist access_token + refresh_token in `_hull_audit_log.metadata` for `retain_days` (default 365). Keys are compared lower-cased with `_` and `-` dropped (so `accessToken`, `idToken`, `refresh-token` match too), and the scrub reaches nested tables / arrays up to 8 levels (deeper ones are dropped) - audit 44. If you need to log claim details, pull them out by name in your custom `audit_metadata` (e.g. `return { factors = "oauth:" .. ctx.provider, sub = ctx.claims.sub }`) - never pass the raw `ctx` through.

**cookie**. Cookie helpers (not middleware).
- `cookie.parse(header)` → table `{ name = value, ... }`. When a name
  appears more than once the **first** occurrence wins (browsers send the
  most specific path first). Values are decoded the same way in both
  runtimes: surrounding double quotes stripped, `%XX` escapes decoded; a
  malformed escape (or bytes that are not UTF-8) leaves the value as sent.
- `cookie.serialize(name, value, opts)` → `Set-Cookie` header string. The
  value is percent-encoded (the `encodeURIComponent` set) in both runtimes,
  so `parse` reads back exactly the value given. (Lua wrote it raw before:
  a value with characters outside that set now goes out encoded.)
  - `opts.path` (default: `"/"`), `opts.httponly` (default: `true`), `opts.secure`, `opts.samesite` (default: `"Lax"`), `opts.max_age`, `opts.domain`.
- `cookie.clear(name, opts)` → `Set-Cookie` header with `Max-Age=0`.

**jwt**. JWT sign/verify (HS256 only, not middleware).
- `jwt.sign(payload, secret)` → token string. Auto-sets `iat`.
- `jwt.verify(token, secret)` → payload table, or `nil, "error reason"`.
  A token whose header lists `crit` extensions is refused (none are
  implemented; RFC 7515 §4.1.11).
- `jwt.decode(token)` → payload table or nil (no signature check).

**logger.middleware(opts)**. Request logging with logfmt output and auto-assigned request IDs.
- `opts.skip`. List of paths to skip (exact match, e.g. `{"/health"}`)
- `opts.include_headers`. List of header names to include in log line
- Sets `X-Request-ID` response header and `req.ctx.request_id`.
- Helpers: `logger.generate_id()`, `logger.format_line(entries)`, `logger.should_skip(path, skip_list)`.
- Returns `0` (always continues).

**validate.check(data, schema)**. Declarative input validation.
- `schema` maps field names to rule tables.
- Rules: `required`, `trim`, `type` (`"string"`, `"number"`, `"integer"`, `"boolean"`; any other type raises `validate: unknown type ...` - a schema error, whatever the input; audit 44), `min`, `max`, `pattern`, `oneof`, `email`, `fn` (custom validator: return `true` / `nil` for valid, `false` for invalid - the error is `message` or "is invalid" - or a string error message; any other return fails closed), `message` (custom error).
- `min`/`max` apply to string length or numeric value depending on field type. A string's length is its characters - Unicode code points - in both runtimes, so `"été"` is 3 and an emoji is 1 (audit 17: Lua counted bytes and JS UTF-16 units); a Lua string that is not valid UTF-8 counts its bytes.
- JS reads only the data object's own properties: an inherited `constructor` or `toString` is absent (audit 17).
- Returns `(ok, errors)` where `errors` maps field names to error strings.

**form.parse(body)**. URL-encoded form body parsing.
- Decodes `application/x-www-form-urlencoded` format.
- Handles `+` → space and `%XX` percent-encoding. Last value wins for duplicates.
- Returns table `{ field_name = value, ... }` (empty table for nil/empty input).

**i18n**. Internationalization: locale detection, message bundles, formatting.
- `i18n.load(name, tbl)`. Register a locale with translations and format rules.
- `i18n.locale(name?)`. Get or set the active locale. **Process-global**: every request shares it, so a handler that sets it and then yields or awaits (`db.async`, `http.fetch`, a timer) can resume to another request's locale. Use it only for single-request code; pass the locale explicitly with `t_in` otherwise.
- `i18n.t(key, params?)` → translated string. Supports `${variable}` interpolation and dot-path keys.
- `i18n.t_in(locale, key, params?)` (JS `i18n.tIn`) → the same, in an explicit locale, without touching the active one - safe across a yield.
- `i18n.number(n)` → formatted number (locale-specific decimal/thousands separators).
- `i18n.date(timestamp)` → formatted date string. Every `YYYY` / `MM` /
  `DD` / `HH` / `mm` / `ss` in the pattern is replaced (both runtimes). A
  timestamp outside years 0000-9999 comes back as its plain text, as a NaN
  does, instead of raising.
- `i18n.currency(amount, code)` → formatted currency string (symbol + locale rules).
  NaN / infinities / amounts past 2^53 minor units fall back to a plain
  rendering instead of raising.
- `i18n.number_in(locale, n)`, `i18n.date_in(locale, ts)`,
  `i18n.currency_in(locale, amount, code)` (JS `numberIn` / `dateIn` /
  `currencyIn`) → the same in an explicit locale, safe across a yield.
- `i18n.detect(accept_language_header)` → best matching locale name or nil.
  Ranges are tried by `q` (highest first; equal `q` in header order); a
  range with `q=0` (or an unparseable `q`) is not acceptable and is skipped.
  The fallback that maps `en` to a loaded `en-GB` / `en_GB` walks the loaded
  names in sorted order, so the pick is deterministic and the same in both
  runtimes.

**transaction**. Wraps handlers in SQLite transactions.
- `transaction.middleware()`. Post-body middleware that sets `req.ctx._txn = true` for downstream use.
- `transaction.run(fn)`. Wraps `fn` in `db.batch()` (BEGIN IMMEDIATE → fn() → COMMIT, ROLLBACK on error).
  A `db.batch` inside another on the same connection runs in a SAVEPOINT of
  the outer transaction (DuckDB: joins it): its writes commit with the outer
  one and its error rolls back only its own writes. (It used to issue its
  own BEGIN / COMMIT, committing the caller's transaction early on Postgres
  and MySQL.) MySQL commits the open transaction around every DDL statement
  (even one that fails). In a top-level batch the backend then opens a new
  transaction for the rest of it (what ran before the DDL stays committed);
  in a nested batch it cannot - the outer batches' savepoints went with the
  commit - so the batches report their transaction lost and fail.
- `transaction.try(fn)` → `(ok, err)`. Like `run` but returns error instead of throwing.
  JS: `transaction.attempt(fn)` → `[ok, err]`, also exported as `transaction.try`.

**idempotency**. Idempotency-Key middleware with response caching.
- `idempotency.init(opts)`. Creates `_hull_idempotency_keys` table. `opts.ttl` = key lifetime in seconds (default: `86400`); it and the middleware's own `opts.ttl` must be a whole number of seconds in 1..31622400 (366 days), or they raise (audit 15; the upper bound, audit 26, keeps the expiry inside a 32-bit INTEGER column on PostgreSQL / MySQL).
- `idempotency.middleware(opts)`. Post-body middleware intercepting POST (configurable via `opts.methods`).
  - `opts.header_name`. Header to read key from (default: `"idempotency-key"`).
  - `opts.get_principal`. `function(req) -> string|number` for per-user scoping. Whatever it (or the default) returns is stored as text (audit 10): `nil` / `false` / `""` is `"__anon"`, a number its decimal string (a number reached MySQL's VARCHAR column as a number, which compared it numerically), a principal over 255 characters - or one already spelled `sha256:...` - becomes `"sha256:" ..` the hex SHA-256 of itself (it failed the insert, or a lax MySQL truncated it so two principals shared keys), and any other type (a table / object, a Promise) is an error. Default: `"session:" ..` the session's `user_id`, else `"user:" ..` the first of the JWT user's `sub` / `id` / `user_id` that is an id, else `"__anon"` - each id read as the stdlib reads user ids everywhere (a non-empty string as is, an integer - Lua `42.0` too - as its decimal string; `""`, a fraction or a table is no id), the same in both runtimes (audit 23) (shared by every anonymous caller: mount the middleware after authentication; it logs a warning once when 20 keyed requests in a row were anonymous). A **custom** `get_principal` that returns `nil` / `false` / `""` (JS: `null` / `undefined` / `false` / `""`) no longer shares `"__anon"` (audit 11): that request skips the idempotency layer - the handler runs, nothing is stored or replayed - and a warning is logged once per middleware. A lookup that failed must not let every caller it could not identify replay each other's responses; return `"__anon"` explicitly to share one scope. Session principals were the bare `user_id` before audit 9, so a session user whose id read `user:5` shared JWT user 5's keys; a key stored for a session user before the upgrade is not replayed after it (it simply expires).
  - Cache hit + same fingerprint → returns cached response (handler skipped).
  - Cache hit + different fingerprint → returns 409 Conflict.
  - Fingerprint: `SHA-256(method + path + body)`.
- `idempotency.respond(req, res, status, data)`. Sends response and caches it for replay. The response is stored BEFORE it is sent, body and headers base64 encoded, so a body holding bytes that are not UTF-8 or a NUL (or, in JS, a lone surrogate) replays byte-exact on every backend; a store that still fails (a body past the column, a lost connection) marks the key processed, and its retries get a 409 rather than running the handler again (audit 39). A client key that is not printable ASCII is a 400. Works on MySQL (the `key` column is quoted; `key` is a reserved word there).
  The body is encoded once, inside the store's guard, and that exact string is sent (with `Content-Type: application/json` unless `extra_headers` names one); a value that cannot be encoded marks the key processed (unstored) and the error is raised (audit 44: the encode ran before the guard, leaving the key in flight).
- An in-flight key is held for 660 s (the 10 min `http.fetch` ceiling plus a minute, as the outbox's claim lease), whatever the key's `ttl` - a retry while the handler may still be parked on a fetch gets 409 rather than running it again (audit 44: the lease was 300 s, or the TTL if shorter).
- `idempotency.complete(req)`. Marks key as processed without caching response body.
- **Replay-header allowlist (security):** when `idempotency.respond` is
  called with `extra_headers`, only headers on a strict allowlist are
  emitted AND persisted to SQLite. Allowed: `Content-*`, `Location`,
  `ETag`, `Last-Modified`, `Cache-Control`, `Vary`, the stdlib's own
  `X-Request-ID` / `X-RateLimit-*` / `X-Idempotency-Replay`, plus
  `X-Content-Type-Options`, `X-Frame-Options`, `Strict-Transport-Security`,
  `Content-Security-Policy`, `Referrer-Policy`, `Permissions-Policy`.
  Anything else. Especially credential headers like `Set-Cookie`,
  `Authorization`, `X-Auth-*`, `X-API-Key`, `X-CSRF-*`,
  `X-Forwarded-Authorization`, `X-Amz-Security-Token`, etc.. Is dropped
  silently on BOTH the cache-write and replay paths. Set credential
  headers via a separate middleware (e.g. session.create) instead of
  passing them through `respond()`'s `extra_headers`.
- `idempotency.cleanup()` → count of deleted expired keys.

**outbox**. Transactional outbox for reliable side-effect delivery.
- `outbox.init(opts)`. Creates `_hull_outbox` table. `opts.max_attempts` (default: `5`; a whole number >= 0, else an error - audit 25).
- `outbox.enqueue(opts)`. Enqueue a delivery (call inside a transaction).
  - `opts.kind`. Delivery type (e.g. `"webhook"`, `"email"`).
  - `opts.destination`. Target URL or address.
  - `opts.payload`. Payload string.
  - `opts.headers`. JSON-encoded headers (optional).
  - `opts.idempotency_key`. Dedup key for delivery (optional; `""` is no key, stored NULL in both runtimes - audit 44).
  - `opts.max_attempts` (whole number >= 0) and `opts.delay` (seconds: a finite number or a numeric string, rounded up to whole seconds; anything else is an error / TypeError - audit 25).
- `outbox.flush(opts)`. Deliver pending items. Exponential backoff (`2^attempt * 10s`, capped at 1hr). Delivery waits on the network, so flush raises inside `db.batch` / an open transaction, and a [runtime refusal](#runtime-refusal-codes) is never counted as a failed attempt: the claim is given back and the row stays pending. A `wait_refused` refusal (middleware, outside a handler) is raised (audit 18); a `busy` one (the VM's fetch cap, its off-heap copy total) stops the flush, which returns with `busy = true` (Lua) / `busy: true` (JS) and leaves the rest of the rows pending, unattempted (audit 35).
- `outbox.middleware()`. Sets `req.ctx._outbox_flush = true` for auto-flush.
- `outbox.stats()` → `{ pending, delivered, failed }` counts.
- `outbox.cleanup(max_age, opts?)`. Delete old delivered items. `max_age` (seconds, default 7 days) must be a finite number >= 0, else it raises; `opts.also_failed` (`alsoFailed`) also deletes failed rows created more than `max_age` ago - in both runtimes (audit 44: Lua had no such option).

**inbox**. Inbox deduplication for incoming events/webhooks.
- `inbox.init(opts)`. Creates `_hull_inbox_processed` table. `opts.ttl` = record lifetime (default: `86400`); it and the per-call `{ ttl }` of `mark_processed` / `check_and_mark` must be a whole number of seconds in 1..31622400 (366 days), or they raise (audit 15, audit 26).
- `inbox.is_duplicate(message_id, source?)` → boolean. Default source: `"default"`; an empty `source` is the default source too, in both runtimes (audit 44: Lua kept `""` as a source of its own). `message_id` and `source` are strings or integers (an integer is stored as its decimal string, so `42` and `"42"` are the same source); any other type, or one over 255 characters, raises (audit 10 added the check for `source`).
- `inbox.mark_processed(message_id, source?, opts?)`. Record as processed.
- `inbox.check_and_mark(message_id, source?, opts?)` → boolean (true = duplicate, false = new + marked).
- `inbox.cleanup()` → count of deleted expired records.

**template**. HTML template engine with compile-once, render-many caching.

```lua
local template = require("hull.template")
template.render("pages/home.html", data)       -- load + compile + render (cached)
template.render_string(source, data)            -- compile from string + render
template.compile("pages/home.html")             -- returns function(data) -> string
template.clear_cache()                          -- clear compiled function cache
```

Template syntax:
- `{{ var }}`. HTML-escaped output
- `{{ var.path }}`. Dot path lookup (nil-safe)
- `{{ var | filter }}`. Pipe filter (`upper`, `lower`, `trim`, `length`, `default: value`, `json`, `raw`)
- `{{{ var }}}`. Raw (unescaped) output
- `{% if var %}` / `{% elif var %}` / `{% else %}` / `{% end %}`. Conditionals
- `{% for item in list %}` / `{% for key, val in obj %}`. Iteration
- `{% block name %}` / `{% extends "parent.html" %}`. Template inheritance
- `{% include "partial.html" %}`. Include partials
- `{# comment #}`. Stripped from output

Templates are loaded from `app_dir/templates/` in dev mode. In built binaries, templates are embedded as byte arrays via `hull build` or `make APP_DIR=...`.

**JS API** (camelCase):
```javascript
import { template } from "hull:template";
template.render("pages/home.html", data);       // load + compile + render (cached)
template.renderString(source, data);             // compile from string + render
template.compile("pages/home.html");             // returns (data) => string
template.clearCache();                           // clear compiled function cache
```

**Template engine details:**
- **Compilation:** Templates are parsed (lexer → recursive-descent parser → AST), then code-generated to native Lua/JS source and compiled via `luaL_loadbuffer` (Lua) or `JS_Eval` (JS). Compiled functions are cached. Compile once, render many.
- **XSS safety:** All `{{ }}` output is HTML-escaped by default (`& < > " '` → entities). Only `{{{ }}}` and `| raw` bypass escaping.
- **Dot paths are nil-safe:** `{{ user.address.city }}` returns empty string if any intermediate is nil/undefined. No errors.
- **Dot paths read data only:** each segment is an own property (JS) / a raw table field (Lua, `rawget`, no `__index`); a function value renders empty, so `{{ title.rep }}` cannot print a native address (audit 26). A loop variable bound to a function (`{% for it in list %}{{ it }}`, the value of `{% for k, v in obj %}`) reads as nil / undefined too, in output, filters and `{% if %}` (audit 49).
- **For-loop variables are scoped:** Inside `{% for item in items %}`, `item` refers to the loop variable, not `data.item`.
- **Lua truthiness caveat:** In Lua, empty tables `{}` and `0` are truthy. Use a boolean flag like `has_items = #items > 0` when checking emptiness in `{% if %}`.
- **Filters:** `upper`, `lower`, `trim`, `length`, `default: "value"`, `json`, `raw`. Filters chain: `{{ name | trim | upper }}`.
- **`safe_url`:** for a URL in `href` / `src` / `action`. Keeps http(s), mailto and relative URLs (anything else becomes `#`) and percent-encodes `"` `'` `<` `>` backtick, whitespace and control characters, so the result is inert in both `{{ }}` and `{{{ }}}` output (audit 26).
- **Inheritance:** `{% extends "base.html" %}` loads parent, child overrides `{% block name %}` content. Multi-level inheritance supported. Circular extends detected.
- **Includes:** `{% include "partials/nav.html" %}` inlines the partial's AST. Included templates share the same data context.
- **Template directory:** Place templates in `app_dir/templates/`. Names are relative paths (e.g. `"pages/home.html"`, `"partials/nav.html"`, `"base.html"`).
- **CSP nonce:** No engine magic needed. Pass nonce as data: `template.render("page.html", { csp_nonce = nonce })`, use `<script nonce="{{ csp_nonce }}">` in template.

**csv.parse(text, opts?)**. Parse CSV text (RFC 4180).
- `opts.headers`. First row is header; returns objects (default: `false`)
- `opts.separator`. Field delimiter (default: `","`); `opts.quote` the
  quote character (default `'"'`). Each must be ONE ASCII character, not CR
  / LF, and they must differ - anything else raises (parse and encode).
- `opts.max_rows` (`maxRows` in JS, default 100000). Input with more rows
  raises.
- A leading UTF-8 byte-order mark is dropped.
- Returns array of row arrays, or row objects if `headers = true`.

**csv.encode(rows, opts?)**. Encode rows as CSV text.
- `opts.headers`. Rows are objects; emit header row (default: `false`).
  `opts.columns` (an array of names) sets the header explicitly in both
  runtimes. Without it, the header is the union of every row's keys:
  - Lua: the rows' string and number keys, sorted by their text (other keys
    are skipped) - Lua tables have no key order.
  - JS: own enumerable keys in first-seen order - the first row's keys in
    their `Object.keys` order (integer-like keys first, ascending, then
    string keys in insertion order), then each key a later row adds, in the
    order it appears. `[{title:"t", id:1}]` gives `title,id`.
  A row missing a header key gets an empty cell.
- `opts.separator` / `opts.quote`. As for `parse` (one ASCII character each).
- `opts.sanitize_formulas` (`sanitizeFormulas` in JS, default **`true`**).
  A cell beginning with `= + - @` (or a tab / CR) gets a leading `'`, so a
  spreadsheet opening the export treats it as text, not a formula or DDE
  call. Plain numbers (`-5`, `+3.2`, `1e-3`) are left alone. Pass `false`
  for output that is not meant for a spreadsheet.
- Returns CSV string.

**tar** (`hull.archive.tar` / `hull:archive:tar`). ustar (`.tar`) archive
handling backed by the shared C core (`cap/tar.c`) - the SAME core `hull tools
install` uses for signed bundles. Namespaced under `hull/archive/` as the
container-format family (a future `zip` would be a sibling; stream codecs like
gzip belong under a separate `hull/compress/`). `parse`/`create` are pure
byte<->table transforms (no authority); `extract`/`pack` COMPOSE the fs
capability, so they enforce `manifest.fs.write` / `fs.read` exactly like
`fs.write`/`fs.read` (path validation + allowlist), NOT the trusted install-path
extractor. `parse`/`create`/`extract` accept any buffer type (string /
`MappedBuffer` / `WasmBuffer` / `ArrayBuffer`) for the archive bytes.
- `tar.parse(bytes)` -> array of `{ name, data, size, mode, is_dir }` (JS:
  `isDir`; `data` is a Lua string / JS `ArrayBuffer`). Malformed / truncated /
  traversal-bearing archives return `nil, err` (Lua) / throw (JS). So do
  archives using a name extension the reader does not implement - a pax
  header (typeflag `x`, `g` or Solaris `X`) carrying a `path`, `linkpath`,
  `size` or sparse-file record, a malformed pax record, GNU long names / links
  (`L` / `K`), or a non-empty POSIX ustar prefix field - since skipping them
  read members under a different name than `tar` does (audit 15). Other pax
  records (mtime, uid, xattrs - bsdtar, macOS's tar, writes them) are skipped
  (audit 16). Member names must fit the 100-byte ustar name field.
- `tar.create(entries)` -> archive bytes (Lua string / JS `ArrayBuffer`). Each
  entry is `{ name, data?, mode?, is_dir? }` (JS: `isDir`; `mode` defaults 0644).
  An absolute or `..`-bearing member name is refused.
- `tar.extract(bytes, dest_dir)` -> `true` | `nil, err` (JS: throws on error).
  Writes each member under `dest_dir` via the fs capability (needs
  `manifest.fs.write`). Directory entries are skipped (file writes create their
  parents; empty dirs are dropped). Each member is charged to the instruction
  budget before it is written, as `fs.write` is (1 unit per 8 bytes, plus 1
  per member; audit 16).
- `tar.pack(files)` -> archive bytes. `files` is an array of path strings or
  `{ path, name? }` tables; each is read via the fs capability (needs
  `manifest.fs.read`) and added as a member (name defaults to the path).
- Limits (audit 15): `create` / `pack` take at most 65536 entries
  (`HL_TAR_CREATE_MAX_ENTRIES`), and refuse (`nil, err` / throw) an archive
  larger than the VM heap limit before building it (`pack` keeps a running
  total and stops before the file that would pass it); the C core caps any
  archive at 1 GiB. Each file `pack` reads is charged to the instruction
  budget before the read (1 unit per 8 bytes), and the build 1 unit per 64
  bytes. `fs.read` is held to the same rule: a file larger than the heap limit
  is refused (`nil, "file_too_large"` / a `RangeError`) and the read charged
  before it runs.

**qrcode**. QR Code generator (ISO/IEC 18004). Pure Lua / JS, byte
mode, all four EC levels, versions 1-40, all 8 mask patterns scored
per spec. Algorithm structure adapted from Project Nayuki's
MIT-licensed QR Code generator library; tables transcribed from
ISO/IEC 18004:2015 Annex E + Table 9 and cross-verified against
Python's `qrcode` library on 48 input / EC / mask combinations.

- `qrcode.encode(text, opts?)` → `{ matrix, size, version, ec_level, mask }` (JS: `ecLevel` in place of `ec_level`).
  Matrix is 1-indexed; cells are 0 (light) or 1 (dark).
  - `opts.ec_level` (Lua) / `opts.ecLevel` (JS). `"L"|"M"|"Q"|"H"`, default `"M"`.
  - `opts.mask`. An integer `0..7` to force a specific mask (anything else
    raises); omitted runs the 8-mask score-and-pick selector per spec 8.8.2.
- `qrcode.svg(text, opts?)` → SVG string.
  - `opts.scale`. Pixel size per module, an integer 1-64 (default 4).
  - `opts.margin`. Quiet-zone modules around the QR, an integer 0-64
    (default 4). Any other scale / margin raises: both are written into
    the SVG markup.
  - `opts.dark` / `opts.light`. Colors (default `"#000"` / `"#fff"`).
    Pass `light: "none"` for transparent background.
- The payload is encoded in byte mode as UTF-8: a Lua string's bytes as
  they are, a JS string's UTF-8 encoding (a lone surrogate as U+FFFD). Both
  runtimes produce the same code for the same text. `text` must be a string.

Used by `hull/web/middleware/totp` for enrollment QR rendering;
also useful for WiFi codes, contact cards, payment links, etc.

**pagination** (`hull/web/pagination@1`). Page math for list views.
- `pagination.from_query(req, opts?)` (JS `fromQuery`) → `{ page, per_page, offset, limit }`
  from `req.query.page` / `req.query.per_page`. Options: Lua `default_per_page`
  (20) / `max_per_page` (100); JS `defaultPerPage` / `maxPerPage`.
- `pagination.render(total, opts)` → `{ total, pages, page, per_page, prev, next,
  has_prev, has_next, show, links }` (the same snake_case result keys in both
  runtimes; `links` holds `{ page, url, active }` or `{ ellipsis = true }`).
  Options: `page`, `per_page` (snake_case in both runtimes), `window` (2), and
  the link base and default page size - Lua `base_url` / `default_per_page`,
  JS `baseUrl` / `defaultPerPage` (a `base_url` / `default_per_page` key is
  ignored in JS).

**search**. Full-text search backed by SQLite FTS5.
- `search.create_index(name, columns, opts?)`. Create FTS5 virtual table.
- `search.index(name, id, fields)`. Insert/replace document.
- `search.remove(name, id)`. Delete document.
- `search.query(name, query, opts?)`. Full-text search. Returns `{id, rank}` array.
  - `opts.limit` (default: 20), `opts.offset` (default: 0)
  - `opts.snippet = {column, tokens, before, after, ellipsis}` / `opts.highlight = {column, before, after}` add a `snippet` / `highlight` field. `column` is an integer in 0..32767 and `tokens` an integer in 1..64; a string, a fraction, NaN or a value out of range raises (audit 44). `column` defaults to 1, the first indexed column (0 is the id), in both runtimes, and `snippet` and `highlight` may be asked for together (audit 44 round 2: JS defaulted to the id, Lua ignored `highlight` beside `snippet`). `max_query_len` / `maxQueryLen` counts UTF-8 bytes in both runtimes. `search.index` takes at least one column, each a string or a number (JS: a null / undefined value is no column). The indexed text in it is HTML-escaped; only `before` / `after` (default `<b>` / `</b>`) and `ellipsis` are inserted as given, so the field is safe to render raw (`{{{ r.snippet }}}`) as long as those markers are your own markup (audit 26). The sentinels FTS5 is handed are drawn per query, so indexed text cannot plant your markers (audit 49).
  - `opts.limit` and `opts.offset` clamp: a number or a numeric string
    (`req.query.offset`) counts, is floored and clamped to 1..1000 (limit) /
    0..2147483647 (offset); anything else (a non-numeric string, NaN, a
    boolean) takes the default. They are bound parameters, never
    interpolated (audit 27; audit 26 raised on them, so `{limit = 5000}`
    became a 500).
  - `opts.max_query_len` (`maxQueryLen`, default 1024) /
    `opts.max_query_terms` (`maxQueryTerms`, default 64) are positive
    integers; a string, a fraction, NaN or a value out of range raises
    (audit 26).
- `search.reindex(name, source_table, opts?)`. Bulk re-index from table.
- `search.drop_index(name)`. Drop FTS5 table.

**Option validation (audit 26).** Options that bound work or retention raise
on a bad value instead of silently turning the bound off:
- `attachment.init`'s `max_size` (`maxSize`) is a finite number > 0, or
  `false` (JS: `null` or `false`) to reset it to unlimited on a re-init.
- `jobs`: `max_attempts` (`maxAttempts`; `init`, `enqueue`, `cron`) is an
  integer in 1..10000 (a NaN or string retried for ever); `enqueue`'s
  `priority` an integer, `throttle` a finite number of seconds >= 0 and
  `concurrency` a whole number >= 0; `cleanup`'s `before` a finite unix
  timestamp (a string deleted every terminal job) and `older_than`
  (`olderThan`) a finite number of seconds >= 0 (`0` deletes every
  terminal job last updated before this second, in both runtimes).
  `throttle`, `before` and `older_than` are rounded up to whole seconds,
  as `run_at` is (audit 27: Postgres refused a fraction). `nil` / JS
  `null` `max_attempts` means "the default" in `init`, `enqueue` and
  `cron`.
- `jobs` (audit 44): a `queue` (`enqueue`, `cron`, `claim` / `work` /
  `run_worker`'s `queue` and `queues`, `pause`, `resume`, `purge`,
  `cleanup`) is a string of at most 255 bytes (`nil` / `""` is
  `"default"`); a number is refused, since it compared numerically against
  the column on MySQL. A job `type` is a non-empty string of at most 255
  bytes and `trace` a string of at most 255 bytes. `run_worker`'s `poll_ms`
  (`pollMs`) and `await`'s `interval` are finite numbers of milliseconds,
  raised to at least 10 (and at most a day); `await`'s `timeout` is a
  finite number of milliseconds >= 0; `concurrency` (1..1024) and
  `max_empty_polls` (`maxEmptyPolls`) are counts (a numeric string counts,
  anything else takes the default). `init`'s `history` is `true`, `false`
  or `{ queues = {...} }`, and `history_retention` (`historyRetention`) a
  finite number of seconds >= 0 (`false` / JS `null` clears it); a NaN
  retention deleted every attempt row. A stored cron schedule whose
  enqueue cannot succeed (a row an older Hull wrote: an empty type,
  `max_attempts` 0) is parked like an invalid spec - `next_run_at` set to
  the disabled marker, `last_error` naming why, a `cron_disabled` event -
  instead of being retried every tick; `jobs.cron` re-enables it. In Lua a
  payload of `false` reaches the handler as `false`, and a payload (or
  signal payload) holding a NUL or bytes that are not UTF-8 is stored as
  results are (`b64:` + base64 of the JSON).
- `email.send` refuses an address holding a C1 control character
  (U+0080-009F, including NEL) or a Unicode line / space separator, as the
  auth-flows address check does, in both runtimes.
- `htmx.form`'s `field_error` / `field_attrs` (`fieldError` / `fieldAttrs`)
  read only the errors object's own keys: a field named `constructor` or
  `toString` no longer renders an inherited value.

**rbac**. Role-based access control backed by SQLite.
- `rbac.init()`. Creates `_hull_roles`, `_hull_permissions`, `_hull_role_permissions`, `_hull_user_roles` tables.
- `rbac.define_role(name, permissions?)`. Create role with optional permissions: an array of names, or one name as a string; any other non-array raises (audit 44: JS granted a string's characters as permissions).
- `rbac.assign(user_id, role)` / `rbac.revoke(user_id, role)`. Manage user roles.
- `rbac.roles(user_id)` → array of role names.
- `rbac.has_role(user_id, role)` → boolean.
- `rbac.has_permission(user_id, permission)` → boolean.
- `rbac.require_role(role)` → middleware function (403 on denial).
- `rbac.require_permission(perm)` → middleware function (403 on denial).
  Both take a name or a non-empty list of names and raise otherwise when the
  middleware is made; a session user id rbac cannot key (`1.5`, a table,
  `true`, `""`) answers 401 like a missing one (audit 44).

**health**. Liveness (`/health`) and readiness (`/ready`) endpoints with DB ping, custom checks, and server stats.
- `health.register(name, fn)`. Register a custom health check. `fn()` returns `true` or `false`. The name `"db"` is reserved for the built-in DB ping and raises (a check under it overwrote the ping's result). Checks are synchronous: in JS a check that returns a Promise fails (its Promise used to read as `ok`).
- `health.unregister(name)`. Remove a registered check.
- `health.run_checks(opts)` → `{ checks, all_ok }`. `opts.db_check` (default: `true`).
- `health.middleware(opts)`. Returns middleware that intercepts `/health` and `/ready`.
  - `opts.path_health`. Liveness path (default: `"/health"`). Returns `{ status: "ok", uptime }`.
  - `opts.path_ready`. Readiness path (default: `"/ready"`). Returns status, per-check status, uptime.
  - `opts.db_check`. Include DB ping (default: `true`).
  - `opts.details` (default `false`). Also return each check's error text and latency, and the server stats. `/ready` is normally unauthenticated, so the raw error strings (DB driver errors) and stats are opt-in; enable them only behind auth or on a private listener.
  - Returns `1` on health/ready paths, `0` otherwise (passes through to next handler).
  - Readiness returns 503 if any check fails.
- The DB ping uses the default connection in both runtimes. **JS:** `health.setDb(x)` (or `opts.db`) selects another: a connection (`dbModule.connect("name")`), or the `hull:db` module itself, whose default connection is then used.

**etag** (ETag response helpers. Not a middleware) provides wrapper functions for route handlers.
- `etag.json(req, res, data, status?)`. Send JSON response with ETag. Sends 304 if `If-None-Match` matches. Data that encodes to nothing (JS `undefined`) is tagged as `null` (audit 18).
- `etag.text(req, res, text, status?)`. Same for text responses.
- `etag.html(req, res, html, status?)`. Same for HTML responses.
- An empty body has no tag: the three helpers send it with no `ETag` header and never answer it 304 (audit 17: Lua raised, JS sent `ETag: null`).
- `etag.compute(body)` → `W/"<first 16 hex chars of SHA-256>"` or `nil`.
- `etag.matches(req, tag)` → boolean. Checks `If-None-Match` header (comma-separated, `*` wildcard).
- Only computes ETags for GET/HEAD requests. Skips bodies > 1 MB.

**db.udf**. User-defined SQL functions backed by Lua/JS callbacks or WASM modules.
- `db.udf.register(name, fn, opts?)`. Register scalar UDF (Lua/JS function).
- `db.udf.register(name, {step, finalize}, opts?)`. Register aggregate UDF.
- `db.udf.register(name, "module_name", opts?)`. Register WASM-backed UDF.
- `db.udf.unregister(name)`. Remove a registered UDF.
- A UDF runs inside the statement that calls it, so it cannot `query` / `exec`
  on its own connection: such a call is refused ("a user-defined function
  cannot query its own connection"). Before, it could evict or reset the
  statement still being stepped.
- `opts.deterministic`. Boolean, enables SQLite optimizer (default: false)
- `opts.aggregate`. Boolean, WASM aggregate mode (default: false)
- `opts.args`. Number of arguments (-1 = variadic, default: 1)
- `opts.gas`. Per-row gas limit for WASM UDFs (default: 100K)
- Names must start with `hull_` to prevent shadowing SQLite built-ins.
- A UDF is registered on the connection whose `udf` you call (`db.default()`,
  `db.connect(name)`, or a SQLite `db.open(dsn)` connection) and runs only in
  that connection's own synchronous statements (`conn.query`, `conn.exec`, ...).
  `conn.async` runs on a worker connection, which has no UDFs: a query there
  that calls one fails with `no such function`. That holds for Lua/JS and WASM
  UDFs alike.
- On a `db.open(dsn)` connection, `close()` (or the connection being collected)
  drops its UDFs; `close()` called from inside one of that connection's own
  statements (from a UDF it is running) is refused. A UDF that refers to its
  own connection does not keep it alive. Its `udf` methods only ever register
  on that connection: called with another connection object as `this`, they
  throw (JS).

**image**. Image creation, encoding, and decoding via pluggable codec vtable (stb_image default).
- `image.new(w, h, format, pixels)` → HlImage. Formats: `"rgba8"`, `"r8"`, `"rgba16float"`, `"r32float"`.
- `image.from_buffer(buf, w, h, format)` → HlImage. Zero-copy borrow from a `MappedBuffer`/`WasmBuffer` (the source's bytes back the image directly). The borrow is refcounted: closing the source (`buf:close()`) while the image is alive is safe and defers the source's actual munmap/free until the last borrowing image is freed (no dangling pixels). Other sources (string, `ArrayBuffer`/typed array, another image) have no refcountable object to pin and are copied.
- `image.decode(data, format?)` → HlImage. Auto-detects PNG/JPEG/BMP from magic bytes. A JPEG with more than 100 scans is refused (audit 18).
- `image.encode(img, format, opts?)` → bytes. `format` is `"png"` or `"jpeg"` (BMP is decode-only; anything else fails with `unsupported_format`), and the image's format must be `"rgba8"` or `"r8"` (else `unsupported_pixel_format`). `opts.quality` for JPEG (default 90). The encoder works outside the VM heap, so an image larger than the heap limit (a zero-copy view of a mapping or a `WasmBuffer` can be) is refused with `image_too_large` before it runs (audit 18).
- An image's own pixels (`image.new`, a copying `from_buffer`, `decode`, `from_wasm`, `gpu.texture_read`) are allocated from the VM's heap, so they count against its memory limit (64 MB by default): an image that does not fit fails like any other allocation (`decode` fails with `out_of_memory`). A borrowing `from_buffer` costs nothing extra.
- `img:width()`, `img:height()`, `img:format()`, `img:size()`. Properties.
- `img:pixels()`. Raw pixel bytes.
- `img:close()`. Explicit free (GC handles it otherwise).

### WebSocket Endpoints

Register WebSocket endpoints with `app.ws(path, callbacks)`. Server-side connections are managed via the `HlWsRegistry`.

**Lua:**
```lua
local ws = require("hull.web.ws-server")
app.ws("/ws/chat", {
    on_open = function(conn)
        log.info("connected: " .. conn:id())
    end,
    on_message = function(conn, msg, is_binary)
        ws.broadcast("/ws/chat", msg)
    end,
    on_close = function(conn, code, reason)
        log.info("disconnected: " .. conn:id())
    end,
})
```

**JavaScript:**
```javascript
import { wsServer } from "hull:web:ws-server";
app.ws("/ws/chat", {
    onOpen(conn) { log.info("connected: " + conn.id); },
    onMessage(conn, msg, isBinary) { wsServer.broadcast("/ws/chat", msg); },
    onClose(conn, code, reason) { log.info("disconnected: " + conn.id); },
});
```

`msg` is a string for a text frame. For a binary frame (`is_binary` /
`isBinary` true) Lua gets the frame's bytes as a byte-clean string; JS gets
an `ArrayBuffer` (it was a UTF-8-decoded string, which mangled the bytes -
audit 25). Echo one back with `conn.sendBinary(msg)`.

**At shutdown** the server's drain sends every open WebSocket a close frame
(1001). A client that answers within `--drain-timeout` gets `on_close` as
usual; one still open when the server is torn down is closed WITHOUT
`on_close` - the event loop is gone by then, so the handler could not send,
sleep or fetch (audit 15). WebSocket clients (`ws.connect`) are closed
without callbacks too. An operation still pending outside a request (a
fetch, sleep, `db.async` or `worker.dispatch` started from a timer, a
WebSocket callback or `app.main`) is completed if its worker had already
finished it, and otherwise cancelled: its continuation never runs (audit 14).

**Connection object:**
- `conn:id()` / `conn.id`. Monotonic connection ID (getter)
- `conn:path()` / `conn.path`. Endpoint path (getter)
- `conn:send(text)` / `conn.send(text)`. Send text frame
- `conn:send_binary(data)` / `conn.sendBinary(data)`. Send binary frame
- `conn:close(code?, reason?)` / `conn.close(code?, reason?)`. Initiate close
- `conn:ping(data?)` / `conn.ping(data?)`. Send ping
- `conn.data`. Per-connection storage (table/object, lazy-created)

**Module functions** (`hull.web.ws-server` in Lua; the `wsServer` export of
`hull:web:ws-server` in JS):
- `broadcast(path, data [, binary])`. Broadcast to all connections on path, returns count sent
- `connections(path)`. Count active connections on path

**Client WebSocket** (`hull.web.ws-client` in Lua; the `wsClient` export of
`hull:web:ws-client` in JS): `connect(url, handlers)`. Connect to a remote
WebSocket server. No third options argument is read in either runtime.

```lua
local ws_client = require("hull.web.ws-client")
local client = ws_client.connect("ws://other:8080/feed", {
    on_open = function(conn) conn:send("hello") end,
    on_message = function(conn, msg) log.info(msg) end,
    on_close = function(conn, code, reason) end,
    on_error = function(conn, err) log.error(err) end,
})
```

```javascript
import { wsClient } from "hull:web:ws-client";
const client = wsClient.connect("ws://other:8080/feed", {
    onOpen(conn) { conn.send("hello"); },
    onMessage(conn, msg) { log.info(msg); },
    onClose(conn, code, reason) {},
    onError(conn, err) { log.error(err); },
});
```

- Client conn has same `send`/`sendBinary`/`close`/`ping` methods as server conn
- Host allowlist enforced (same as `http.fetch`. Must be in manifest `hosts`)
- Requires running server (`hull` with `-p` port)
- Callbacks fire on the event loop thread (same as server WS callbacks)
- The client lives until it closes: an app need not keep the returned handle
  (in JS a dropped handle was collected, and the connection closed, at the
  next garbage collection - audit 15)

### SSE Endpoints

Register Server-Sent Events endpoints with `app.sse(path, handler)`. The handler receives a request object and a stream object.

**Lua:**
```lua
app.sse("/sse/events", function(req, stream)
    stream:event("welcome", json.encode({ time = time.datetime() }))
    for i = 1, 5 do
        hull.sleep(1000)
        stream:event("tick", tostring(i), tostring(i))
    end
    stream:close()
end)
```

**JavaScript:**
```javascript
app.sse("/sse/events", async (req, stream) => {
    stream.event("welcome", JSON.stringify({ time: time.datetime() }));
    for (let i = 1; i <= 5; i++) {
        await hull.sleep(1000);
        stream.event("tick", String(i), String(i));
    }
    stream.close();
});
```

**Stream object:**
- `stream:event(name, data [, id])` / `stream.event(name, data, id?)`. Send SSE event. `name` = event type (null/nil to omit), `data` = event data (multiline auto-split), `id` = event ID (optional)
- `stream:comment(text)` / `stream.comment(text)`. Send SSE comment (keep-alive)
- `stream:close()` / `stream.close()`. End the stream

**Implementation:** Uses Keel's `kl_sse_begin` / `kl_sse_event` / `kl_sse_end` over chunked transfer encoding. The handler runs as a coroutine (Lua) or async function (JS) that can yield with `hull.sleep()` between events.

### Streamed responses (`res.stream()`)

Any route can stream its body, a POST included: `res.stream(opts)` sends the head at once and
returns a stream whose writes follow as the handler goes on. It is the SSE endpoint of a proxy, a
long-poll that sends keep-alives while it waits, a large export written as it is produced.
Design: [design/gateway_server_gaps.md](design/gateway_server_gaps.md) D1.

```javascript
app.post("/v1/chat/completions", async (req, res) => {
    const s = res.stream({ status: 200, headers: {
        "Content-Type": "text/event-stream", "Cache-Control": "no-cache" } });
    await s.comment("queued");                  // ": queued\n\n"
    await s.event("tick", JSON.stringify(x));   // "event: tick\ndata: ...\n\n"
    await s.write(bytes);                       // raw bytes, unframed
    s.close();                                  // optional: the run's end closes it
});
```

```lua
app.post("/events", function(req, res)
    local s = res:stream({ status = 200, headers = { ["Content-Type"] = "text/event-stream" } })
    s:comment("queued")
    s:event("tick", json.encode(x))
    s:write(bytes)
end)
```

- **`opts`**: `status` 200-599 other than 204 and 304 (default 200); `headers`, string values,
  added as `res.header` adds them (headers set with `res.header` before also go out). After
  `res.stream()` the other body calls and a second `res.stream()` throw.
- **Writes**: `write(data)` (a string or bytes: `ArrayBuffer`, a typed array, `MappedBuffer`,
  `WasmBuffer`), `event(name, data, id)` and `comment(text)` frame SSE exactly as `app.sse`
  does (data split on CR, LF and CRLF; a name or id holding CR, LF or NUL is refused coded
  `invalid`). The bytes are copied when the call is made, so the caller may reuse its buffer at
  once.
- **Backpressure**: a write resolves (Lua: returns) once the client has room for it; a slow
  client parks the writer instead of growing a buffer. One write may be in progress per stream:
  a second is refused coded `busy` (JS: `await` each write). What Hull holds for a stream is
  bounded by the server's stream capacity (1 MiB) plus the one write's copy, which counts on the
  VM's off-heap total under the heap limit (a write too large for it is refused coded
  `too_large`). A write larger than the capacity is sent in pieces.
- **Ending**: the stream ends cleanly when the handler's run ends, or earlier with `close()`
  (`true` when that call ended it). After `close()` the client has the whole response and the
  connection is released, but the handler may go on running; a client hanging up after that
  changes nothing.
- **Failure is visible** (until `close()`; an error after a clean close changes nothing): a handler that fails after the head went out (an uncaught error, the
  instruction or time limit) cannot answer 500; the stream is cut short instead - no terminating
  chunk, the connection closes - so the client can tell. Send your own error event first if the
  client should know why.
- **Client hang-up**: a write on a stream whose client went away rejects (raises) coded `closed`.
- **Where**: a handler's own response, from its own run: `res.stream()` is refused in middleware
  and on a `res` kept from another request.
- **Limits**: writes wait like any Hull wait, so they are refused inside a database transaction
  and in middleware. HTTP/1.1 only today (Hull does not serve HTTP/2). Under `hull test`,
  `test.get` captures the streamed bytes as the response body.

`app.sse` is unchanged; use `res.stream()` when the endpoint is not a GET, needs the request body,
or must send its head before it knows what to send.

### Streaming Multipart Uploads

Routes can opt into streaming `multipart/form-data` parsing via `opts.multipart` on `app.<verb>(...)`. The handler runs before the body is buffered and pulls bytes out of the socket on demand via an iterator. There is no `req.body` for these routes - `req:multipart()` / `req.multipart()` is the only way to read the body.

```lua
app.post("/upload", function(req, res)
    for part in req:multipart() do
        if part.filename then
            for chunk in part:chunks() do
                -- handle binary chunk (Lua byte string, #chunk = bytes)
            end
        else
            local value = part:read()
        end
    end
    res:json({ ok = true })
end, { multipart = { max_part_size = 64 * 1024 * 1024, max_total_size = 256 * 1024 * 1024, max_parts = 32 } })
```

```javascript
app.post("/upload", async (req, res) => {
    for await (const part of req.multipart()) {
        if (part.filename) {
            for await (const chunk of part.chunks()) {
                // chunk is an ArrayBuffer; binary-safe (.byteLength = bytes)
            }
        } else {
            const buf = await part.read();   // ArrayBuffer
        }
    }
    res.json({ ok: true });
}, { multipart: { maxPartSize: 64 * 1024 * 1024, maxTotalSize: 256 * 1024 * 1024, maxParts: 32 } });
```

**Caps**: `max_part_size` / `maxPartSize`, `max_total_size` / `maxTotalSize`, `max_parts` / `maxParts`, `max_headers_size` / `maxHeadersSize`, `max_input_buffer` / `maxInputBuffer`. A streaming route skips the server's `-b` body limit, so a cap left unset (or `0`) takes Hull's default, never unlimited (audit 34; `hl_cap_multipart_effective_config`): headers 16 KiB per part, input buffer 1 MiB, 1000 parts, and a total of the server body limit (`-b`, 1 MB by default) raised to fit one `max_part_size` part with its headers and framing (`max_part_size` itself is bounded by that total). A route that needs more sets an explicit, larger value - one taking several big files sets `max_total_size`. Exceeding any cap raises a parser error which the handler can `pcall` / try-catch to write a structured 4xx response; uncaught errors → 500. Works for both single-read and multi-read bodies - Keel v2.2.0's streaming-async dispatch invokes the handler BEFORE feeding leftover body bytes, so the handler is alive when the cap trips in `on_data`. JS accepts both naming conventions; snake_case wins if both appear.

**`read()` and the heap:** `read()` holds a whole part in memory, so a part larger than the VM heap limit fails the read (Lua raises `out of memory reading a part`; JS rejects with `multipart: part is larger than the heap limit`) and its bytes are charged to the run's instruction budget, in both runtimes (JS since audit 18: it buffered the part off the heap, uncharged). The limit holds for the parts being read at once TOGETHER as well: Lua's accumulators all sit in its VM heap, and JS's (on the server allocator) are counted per VM (`HlJS.mp_read_bytes`) - a read that would take them past the heap limit rejects with `multipart: the parts being read are larger than the heap limit together` (audit 19: per part only, concurrent slow uploads each held up to the limit). Use `chunks()` for big uploads. A size refusal is about that part only (#1014): the bytes read so far are freed, a second `read()` or a `chunks()` of the same part raises (`... read() was refused for size`), and the iterator skips the rest of the part, so later parts read normally. To make sure the client gets your 4xx, keep iterating after you catch the refusal and answer after the loop: if you answer while the body is still arriving, the server reads and discards at most 64 KiB / 500 ms of it before closing, and a client still sending can get a connection reset instead of the response. Route caps (`max_part_size` / `maxPartSize`, `max_total_size`, `max_parts`, ...) are parser errors and end the stream, so the same applies to them unless the remainder is small.

**Part fields:** `name` (always), `filename` (`nil`/`null` for text fields), `content_type` (Lua) / `contentType` (JS).

**Binary safety:** Lua chunks/`read()` return byte-clean Lua strings. JS chunks/`read()` return `ArrayBuffer` (never JS strings - `JS_NewStringLen` would UTF-8-mangle binary input). To decode text fields in JS, use `new TextDecoder().decode(buf)` (BYOP - QuickJS doesn't bundle it; ASCII can use a manual loop).

**Implementation:**
- Route is registered via `kl_server_route_streaming_async` (Keel v2.2.0+) + a per-runtime factory shim (`hl_{lua,js}_multipart_factory` in `runtime/{lua,js}/routes.c`) that wraps Keel's `kl_body_reader_multipart` with the parkable `hl_cap_multipart_factory` wrapper (`src/hull/cap/body.c`). The async variant means Keel invokes the handler BEFORE feeding leftover body bytes; the handler parks on `NEED_DATA` immediately, and `on_data` resumes it for both leftover and subsequent socket reads.
- The iterator drives `kl_multipart_next()` and on `NEED_DATA` parks the handler via `hl_cap_multipart_park`, sets `c->state = KL_CONN_READING_BODY`, and yields (Lua coroutine / pending JS Promise). The body reader's `on_data` callback fires the park and resumes.
- Handlers that respond without iterating (e.g. auth rejection): Keel forces `keep_alive=0` so stranded body bytes don't bleed into a re-used connection's next request.
- Bindings live in `src/hull/runtime/lua/mod_request.c` and `src/hull/runtime/js/mod_request.c`.

**Known limitations:**
- Live connection required - in-process `hull test` dispatch raises on first `NEED_DATA`. End-to-end coverage is in `tests/e2e_multipart.sh` (run via `make e2e-multipart`).
- (JS) A multipart read that must wait for more body and an attached async op (`hull.sleep`, `db.async`, `http.fetch`, ...) cannot share the request's connection: each takes over its state (the op suspends it, the park sets it reading). So an op started while a read is parked throws a `TypeError` (`Promise.all([it.next(), hull.sleep(10)])`), and so does a read that needs more body after the handler awaited such an op (`for await (const p of req.multipart()) { await db.async.exec(...) }` once the parser needs the next socket read). Both used to corrupt the connection: a partial response went out mid-upload, or the upload stalled until the body timeout. Read the body first, then await the ops (Keel's async completion re-arms no read for a resumed handler that waits for more body - a Keel follow-up).
- `Part` is invalidated after the next iter step (parser is forward-only - don't stash parts past their iteration).
- `chunks(n)` accepts a min-bytes hint that's currently advisory (each parser event = one chunk; coalescing is a follow-up).
- Mid-stream connection close leaks the parked continuation - production deployments should run behind a reverse proxy with request timeouts.

See [docs/multipart.md](multipart.md) for the full API + `examples/multipart_upload/` for a runnable Lua + JS demo.

### Static File Serving

Convention-based: place files in `app_dir/static/`, they're served at `/static/*`.

- **Dev mode:** Reads from disk via `kl_response_file()` (zero-copy sendfile). `Cache-Control: no-cache`.
- **Build mode:** Files are embedded in the binary via `hl_app_entries[]` (with `static/` prefix) and looked up via VFS (`hl_vfs_find`). `Cache-Control: public, max-age=86400`.
- **ETag/304:** `W/"<size_hex>"` for embedded, `W/"<mtime_hex>-<size_hex>"` for filesystem. Returns 304 on `If-None-Match`.
- **MIME types:** Extension-based lookup (21 types: html, css, js, json, png, jpg, svg, woff2, etc.). Default: `application/octet-stream`.
- **Security:** Rejects `..` path traversal, null bytes, leading `/` in relative paths.
- **Auto-detection:** Middleware is registered only when `hl_vfs_has_prefix(app_vfs, "static/")` returns true or `static/` directory exists on disk. User routes take priority (registered first).

Implementation: `src/hull/static.c` + `include/hull/static.h`. Uses `HlVfs` for O(log n) embedded lookup. Registered as a Keel pre-body middleware via `kl_server_use()`.

Embedding paths:
- `make APP_DIR=myapp`. Makefile discovers all app files, generates sorted `app_registry.c` with single `hl_app_entries[]`
- `hull build myapp`. `build.lua` discovers all files, generates sorted `app_registry.c`
- All file types share one `HlEntry` array, sorted by name (`LC_ALL=C sort`), disambiguated by naming convention: `./` (modules), `templates/`, `static/`, `migrations/`
- At runtime, consumers use `HlVfs` for O(log n) lookups instead of O(n) linear scans

### Recommended Middleware Stack

Order matters. Each middleware runs before the next:

```lua
local cors        = require("hull.web.middleware.cors")
local ratelimit   = require("hull.web.middleware.ratelimit")
local auth        = require("hull.web.middleware.auth")
local csrf        = require("hull.web.middleware.csrf")
local session     = require("hull.web.middleware.session")
local logger      = require("hull.web.middleware.logger")
local health      = require("hull.web.middleware.health")
local etag        = require("hull.web.middleware.etag")
local transaction = require("hull.web.middleware.transaction")
local idempotency = require("hull.web.middleware.idempotency")

session.init()       -- create hull_sessions table
idempotency.init()   -- create _hull_idempotency_keys table

-- Pre-body middleware (runs before body is read)
-- 0. Health checks. /health (liveness) and /ready (readiness)
app.use("GET", "/*", health.middleware())
-- 1. Logging. Assign request ID, log method + path
app.use("*", "/*", logger.middleware({ skip = {"/health"} }))
-- 2. Rate limiting. Reject abusive traffic before doing any work
app.use("*", "/api/*", ratelimit.middleware({ limit = 60, window = 60 }))
-- 3. CORS. Must run before auth so preflight doesn't require credentials
app.use("*", "/api/*", cors.middleware({ origins = { "https://myapp.com" } }))
-- 4. Authentication. Session or JWT
app.use("*", "/api/*", auth.session_middleware({}))

-- Post-body middleware (runs after body is read)
-- 5. CSRF. Needs body for form token (session-based apps only, not JWT)
app.use_post("*", "/*", csrf.middleware({ secret = "change-me" }))
-- 6. Transaction. Wrap mutations in BEGIN IMMEDIATE..COMMIT
app.use_post("POST", "/api/*", transaction.middleware())
-- 7. Idempotency. Cache POST responses by Idempotency-Key header
app.use_post("POST", "/api/*", idempotency.middleware())
-- 8. Route handlers. Use etag.json() instead of res:json() for ETag support
app.get("/api/items", function(req, res)
    local items = db.query("SELECT * FROM items")
    etag.json(req, res, { items = items })
end)
```

### Best Practices

- **Middleware order matters:** Rate limit before auth (reject early, save work). CORS before auth (preflight must not require credentials).
- **Scope middleware to paths:** Use `"/api/*"` not `"/*"` for CORS and rate limiting. Public routes (health checks, static assets) shouldn't be rate limited or require auth.
- **Client address:** `req.remote_addr` is the socket peer's IP in both runtimes (snake_case in JS too; absent when there is no socket, as in `test.get`). Behind a proxy, read the forwarded address only through a module's `trust_proxy` / `trustProxy` option.
- **Use `req.ctx` for data passing:** Middleware stores data in `req.ctx` (e.g. `session_id`, `user`, `csrf_token`) for downstream handlers.
- **CORS origins:** Always list explicit origins in production. Never use `"*"` with `credentials = true`.
- **Rate limiting keys:** The default key is the client IP (IPv6 grouped by /64; `trust_proxy = true`, JS `trustProxy`, takes the last `X-Forwarded-For` entry, for an app behind a reverse proxy), so each client gets its own bucket. A fixed string key rate-limits all clients together. Use a key function for per-user limits: `key = function(req) return req.ctx.user_id or req.headers["x-forwarded-for"] or "anon" end`.
- **CSRF is for cookies only:** Session/cookie auth needs CSRF protection. JWT Bearer auth does not (tokens aren't sent automatically by browsers).
- **Session init at startup:** Call `session.init()` before registering routes. It creates the SQLite table.
- **Lua vs JS differences:** The Lua and JS APIs are functionally equivalent but differ in naming conventions (snake_case vs camelCase) and some defaults. See the JS stdlib source for JS-specific option names.

### Run deadlines (`limits`)

Every uninterrupted run of app code has a wall-clock deadline, on top of the
instruction budget. A run that passes it is stopped with the uncatchable
`run exceeded its time limit` trip (a `try` / `pcall` cannot keep it going),
and an HTTP request whose handler was stopped this way is answered
`503 Service Unavailable: the request exceeded its time limit`. The server
keeps serving: the next request gets a fresh run.

| Run | Default | Set with |
|-----|---------|----------|
| HTTP handler, middleware, SSE endpoint handler (and each resume of one) | 10 s | `limits.request_ms` (JS `limits.requestMs`) |
| Timer (`app.every` / `app.daily`), WebSocket server / client callback, SSE callback (and each resume) | 5 s | `limits.callback_ms` (JS `limits.callbackMs`) |
| `app.main` (and each resume) | 10 min | - |
| Everything else (tasks, `hull test` cases, `worker.dispatch` jobs) | 60 s | - |

```lua
app.manifest({
    modules = { "hull/http-server@1" },
    limits  = { request_ms = 30000, callback_ms = 10000 },
})
```
```javascript
app.manifest({
    modules: ["hull/http-server@1"],
    limits: { requestMs: 30000, callbackMs: 10000 },
});
```

A value is an integer number of milliseconds of at least 1 (capped to a day);
anything else is ignored. The operator's `--max-run-ms N` (`--hull-max-run-ms`
in a built binary) or `HULL_MAX_RUN_MS` overrides every kind, the manifest
included (`0` turns the deadlines off).

**A run, not a request.** A handler that waits - `http.fetch`, `db.async`,
`hull.sleep`, a multipart read - parks, and its resume is a new run with a
deadline of its own, so time spent waiting is never counted. What the deadline
bounds is the time a run holds the event loop. Per-route deadlines are not
supported yet (the router has no per-route options); set the app's limit to
what its slowest route needs, or move that work to `worker.dispatch`.

**Binding time counts toward the instruction budget too.** Every binding call
is charged its measured wall time (64 units per microsecond) past what it
charged explicitly, so a run of the default 100M-instruction budget can spend
about 1.5 s inside bindings. Waits on a peer or a user (a database or Valkey
socket, a synchronous HTTP request, SMTP, the terminal, stdin) and GPU device
waits are not counted. Synchronous WASM guest code IS counted (gas does not
meter AOT code), so about 1.5 s of `compute.call` in one run trips the default
budget; long guests belong in `compute.async`, which runs on a pool thread.
A handler that legitimately does more CPU work in one run (many password
hashes, say) needs `--max-instructions` raised or the work split across runs.

**A blocking call ends by the deadline.** A synchronous `http.get` /
`http.request` and a synchronous `compute.call` / `instance:call` /
`compute.instance()` hold the run for as long as they take, so each clamps its
own timeout to what is left of the run's deadline: under `request_ms = 1500`
a sync `http.get` with a 10 s timeout fails with a timeout after at most
~1.5 s, and a call made once the deadline has passed fails at once without
sending or running anything. `http.fetch` and `compute.async` are not clamped:
the run parks while they wait.

### Request concurrency and input caps (`limits`)

Two kinds of limit apply before your code sees a request, both on by default
(audit convergence §6.4). Configure them with the manifest's `limits` key:

```lua
app.manifest({
    limits = {
        per_ip_concurrency = 32,               -- requests in flight per client; 0 = off
        per_ip_connections = 64,               -- open connections per client; 0 = off
        route_concurrency  = { ["/upload"] = 2, ["/reports/*"] = 4 },
        trusted_proxies    = { "10.0.0.0/8" }, -- whose X-Forwarded-For to believe
        json_max_depth     = 128,              -- nesting of one JSON document
        json_max_keys      = 100000,           -- keys in one JSON object
        regexp_max_source  = 65536,            -- JS: bytes of RegExp source
        normalize_max_input = 1048576,         -- JS: code units for normalize / localeCompare
    },
})
```

```javascript
app.manifest({
    limits: {
        perIpConcurrency: 32,
        perIpConnections: 64,
        routeConcurrency: { "/upload": 2, "/reports/*": 4 },
        trustedProxies: ["10.0.0.0/8"],
        jsonMaxDepth: 128,
        jsonMaxKeys: 100000,
        regexpMaxSource: 65536,
        normalizeMaxInput: 1048576,
    },
});
```

Every number must be an integer of at least 1 (`per_ip_concurrency` also takes
0, as does `per_ip_connections`); anything else is ignored and the default applies.

**Concurrency.** A request is *in flight* from the moment its headers arrive
until its response has been sent - including the time its handler is parked on
`http.fetch`, `db.async`, `hull.sleep` and the like. A client with
`per_ip_concurrency` requests in flight gets **429 Too Many Requests** with
`Retry-After: 1` for the next one; other clients are unaffected. A route listed
in `route_concurrency` with that many requests in flight (from anyone) answers
**503 Service Unavailable** with `Retry-After: 1`. Both refusals happen before
the body is read and before any script runs. A route key is either the app's
own route pattern (`"/users/:id"`) or a path prefix ending in `/*`.

- The default `per_ip_concurrency` is half the server's connection limit
  (`--max-connections`, default 256, so 128): one client can never hold more
  than half the server, and ordinary traffic from one address - a browser's six
  connections and its open SSE streams, an SPA polling, an office NAT, a load
  test at `-c 100` - is not refused. The cap bounds one client's share; it is
  not a rate limit. Lower it for an app with slow handlers and many clients.
- A client is its address: IPv4 as itself, IPv6 by its /64 (one host usually
  holds a whole /64).
- WebSocket upgrades to a WebSocket route are not counted (the connection then
  belongs to the socket); an open SSE stream is a request in flight and counts
  for as long as it stays open.
- A handler whose client hung up keeps counting until the handler finishes.
- The operator flag `--max-requests-per-ip N` overrides the manifest (`0` turns
  the per-client cap off; in a built binary it is `--hull-max-requests-per-ip`).

**Open connections.** Requests are counted once their headers arrive, so a
second cap counts *connections*: `per_ip_connections` (JS `perIpConnections`)
is how many connections one client may hold open at once - idle keep-alive
connections, connections still sending their headers, and upgraded WebSockets
included, each from accept until it closes. A connection over the cap is
closed as soon as it is accepted (on a plain-HTTP listener it gets a
`429 Too Many Requests` first, best effort). The default is half of
`--max-connections`, the same as `per_ip_concurrency`; since every request in
flight needs a connection of its own over HTTP/1.1, lower `per_ip_concurrency`
rather than this one to get 429s for requests. The client is the TCP peer
(IPv4 as itself, IPv6 by /64); connections from a peer in `trusted_proxies`
are not counted - a proxy carries every client's connections. The operator
flag `--max-connections-per-ip N` overrides the manifest (`0` = off; in a
built binary `--hull-max-connections-per-ip`).

```lua
limits = { per_ip_connections = 64 }      -- JS: limits: { perIpConnections: 64 }
```

Two deadlines apply to every connection, operator-set only:

- `--header-timeout MS` (default 10000): a request head must be complete within
  this long of its first byte (of the accept, for a connection's first request,
  a TLS handshake included). More bytes do not restart it.
- `--keepalive-timeout MS` (default 5000): a keep-alive connection that sends
  nothing for this long after a response is closed.

`0` turns either off. While a request is being handled (its body, a parked
handler, an SSE stream) and once a connection is a WebSocket, neither applies;
Keel's `--read-timeout` (30 s, restarted by every byte) still does.

**Behind a reverse proxy, every request has the proxy's address.** With the
default cap, half the server's connections from *all* your users together
would fill it.
Either:

- list the proxy in `trusted_proxies` (exact addresses or CIDRs, the
  `manifest.hosts` syntax). For a request whose TCP peer matches, the client is
  the **last** address in the last `X-Forwarded-For` header - the rule
  `hull.web._request.client_ip(req, true)` uses: a proxy appends the peer it
  saw, so everything to its left is whatever the client wrote. If that last
  entry is not an IP address, the proxy's own address is used. Behind more
  than one proxy layer, have the outer proxy own the header (overwrite it) so
  the last entry is the client. Never list a proxy you do not control: anyone
  who can reach the app through it picks their own key. Keel's PROXY-protocol
  support (when the listener is configured for it) also gives the real client
  as the peer;
- or raise `per_ip_concurrency` (or set it to 0) and rely on the proxy's own
  per-client limits.

A request from a client with no IP address (a UNIX socket) is not limited.

**Input caps.** Hull cannot tell which string came from a request, so these
apply to *every* use in the app VM; the defaults are far above what real
payloads need:

| Cap | Default | Applies to | Over the cap |
|---|---|---|---|
| `json_max_depth` | 128 | Lua `hull.json` decode; JS `JSON.parse` and `hull:json` decode | Lua: error `JSON nested too deeply (limit N)`; JS: `RangeError` |
| `json_max_keys` | 100000 | the same, counted per object (a long array of small records is fine) | `JSON object has too many keys (limit N)` |
| `regexp_max_source` | 64 KiB | JS: every RegExp compiled from a string (`new RegExp`, `match` / `split` with a string pattern) | `RangeError` |
| `normalize_max_input` | 1 MiB | JS: `String.prototype.normalize`, both operands of `localeCompare` | `RangeError` |

A Lua caller can pass its own ceilings for one decode:
`json.decode(str, { max_depth = 1000, max_keys = 1000000 })` (positive integers;
a field left out keeps the configured ceiling). A `worker.dispatch`
JS VM runs with the defaults. The request body size is capped separately by
`--body-max-size` (default 1 MiB; streaming multipart routes have their own
`max_total_size`).

### Outbound host allowlist (`manifest.hosts`)

`http.fetch` and the sync `http.*` calls, `ws.connect` and `smtp.send` reach
only a host `manifest.hosts` admits; `databases.dynamic.hosts`,
`kv.dynamic.hosts` and the `ssh` host lists use the same patterns. An entry is:

| Entry | Admits |
|---|---|
| `"api.example.com"` | that host (case-insensitive), any port |
| `"*.example.com"` | any subdomain, at any depth; not the apex |
| `"*"` | any host |
| `"10.0.0.0/8"`, `"2001:db8::/32"` | an IP literal in the range (never a DNS name) |
| `"$VAR"`, `"${VAR}"` | the value of a variable in `env` or `secrets`, read at each call |

Any of them may name the **one port it admits**: `"127.0.0.1:8081"`,
`"*.internal:9000"`, `"*:443"`, `"10.0.0.0/8:5432"`, and for IPv6, in brackets,
`"[::1]:8081"` or `"[2001:db8::/32]:443"` (a bare IPv6 entry has no port). The
port checked is the one the call dials: the URL's, else its scheme's (80 for
`http` / `ws`, 443 for `https` / `wss`); for `db.open` / `kv.open` the DSN's,
else the backend's (Postgres 5432, MySQL 3306, Valkey 6379); for `smtp.send`
its `port`. An entry without a port admits every port, so `"127.0.0.1"`
reaches every service on loopback; to let an app call one local service, name
its port. A port must be 1-65535 (decimal, no leading zero): a malformed one
refuses the app at load, naming the entry. `limits.trusted_proxies` takes no
port. A refused call names the port when an entry has one
(`host '127.0.0.1:5432' is not in manifest.hosts`).

```lua
app.manifest({
    modules = { "hull/http-client@1", "hull/http-server@1" },
    hosts = { "127.0.0.1:8081", "api.example.com" },   -- the sidecar, one API
})
```

### Local services over a Unix socket (`http.unix_sockets`)

A sidecar on the same host is better reached over a Unix-domain socket than a
loopback port: file permissions decide who can connect, and there is no port
for another local process to reach or to collide on. `http.fetch` and the sync
`http.*` calls dial a socket the manifest declares under `http.unix_sockets`
(JS `http.unixSockets`), at most 16 entries:

| Entry | The socket |
|---|---|
| `"/run/inkleberry.sock"` | that absolute path, as given |
| `"@state/infer.sock"` | under the app's state directory (needs `state = { name = ... }`) |
| `"run/svc.sock"` | under the app directory |

A relative part has no empty, `.` or `..` component and does not start in
`.hull`; a malformed entry refuses the app at load, naming it. The URL scheme is
`http+unix://` (or `https+unix://`), and the authority is the entry's own
spelling, percent-encoded; the path, query and fragment are the request's.
Hull dials the resolved path, so the app never needs to know where its state
directory is. Keel sends `Host: localhost`.

```lua
app.manifest({
    modules = { "hull/http-client@1" },
    state = { name = "myapp" },
    http = { unix_sockets = { "@state/infer.sock" } },
})
local http = require("hull.http-client")
local r = http.async.post("http+unix://%40state%2Finfer.sock/v1/infer", body)
```

```javascript
app.manifest({
    modules: ["hull/http-client@1"],
    state: { name: "myapp" },
    http: { unixSockets: ["@state/infer.sock"] },
});
const r = await httpClient.async.post("http+unix://%40state%2Finfer.sock/v1/infer", body);
```

At each call the path is checked again: below the app or state directory no
component may be a symbolic link, an absolute entry's last component may not be
one, and the file, if it exists, must be a socket. A socket the manifest does
not declare, or one that fails the check, is refused with code `denied`
(`socket 'run/other.sock' is not in http.unix_sockets`). A redirect may not
leave the socket, and a TCP request may not redirect onto one. The whole-request
timeout, the in-flight cap and the refusal codes are those of any request. The
kernel sandbox names the declared sockets on macOS (Seatbelt allows
`network-outbound` to exactly those paths when the app declares no `hosts`); on
Linux the `unix` promise allows `AF_UNIX`, and Landlock cannot restrict
`connect(2)` by path, so there Hull's check is the boundary. A socket path is at
most 103 bytes once resolved (macOS's limit).

### Unix-domain socket exchange (`hull/net/unix-socket`)

Some local services answer over a plain Unix-domain socket, not HTTP: connect,
read until the server closes, parse what it wrote (a health or status
document). `exchange(path, opts)` does exactly that one exchange and nothing
longer-lived: connect, write an optional request, read until the peer closes,
close. The sockets are declared under `net.unix_socket.paths` (JS
`net.unixSocket.paths`; a JS manifest also takes `unix_socket`, never both),
in the same entry forms as `http.unix_sockets`, at most 16. Declaring at least
one is what admits the `hull/net/unix-socket` module:

| Entry | The socket |
|---|---|
| `"/run/hs-tp-watch/*/whole.sock"` | that absolute path, a `*` component standing for one component |
| `"@state/w.sock"` | under the app's state directory (needs `state = { name = ... }`) |
| `"run/w.sock"` | under the app directory |

A `*` must be a whole component (`svc-*` refuses the app at load), may not be
the socket's own name, and may not sit directly under `/`. It matches one
component that is not empty and does not start with `.` (so never `..`, never
a hidden directory, never more than one level). The app names the socket in
an entry's own form, with the `*` filled in; Hull resolves it and checks it on
disk at every call: below the app or state directory - and, for an absolute
entry with a `*`, from the first `*` on - no component may be a symbolic link;
an absolute entry's last component may not be one; the file, if it exists,
must be a socket.

```lua
app.manifest({
    modules = { "hull/net/unix-socket@1", "hull/json@1" },
    net = { unix_socket = { paths = { "/run/hs-tp-watch/*/whole.sock" } } },
})
local unix_socket = require("hull.net.unix-socket")
local json = require("hull.json")

local body, err, code = unix_socket.exchange("/run/hs-tp-watch/" .. service .. "/whole.sock",
                                             { timeout_ms = 3000, max_bytes = 65536 })
if not body then
    -- code: "connect_failed" | "timeout" | "too_large" | "io_error"
    return false, err
end
local state = json.decode(body)
```

```javascript
import { unixSocket } from "hull:net:unix-socket";
app.manifest({
    modules: ["hull/net/unix-socket@1"],
    net: { unixSocket: { paths: ["/run/hs-tp-watch/*/whole.sock"] } },
});
try {
    const r = await unixSocket.exchange(`/run/hs-tp-watch/${service}/whole.sock`,
                                        { timeoutMs: 3000, maxBytes: 65536 });
    const state = JSON.parse(r.text);   // r.bytes is the same answer as an ArrayBuffer
} catch (e) {
    // e.code: "connect_failed" | "timeout" | "too_large" | "io_error",
    // or a refusal: "denied" | "busy" | "wait_refused"
}
```

Options (Lua spelling / JS spelling):

| Option | Default | Bounds |
|---|---|---|
| `request` | none | a string (JS also an ArrayBuffer or typed array), at most 64 KiB. After a non-empty request the write side is shut, so the server reads EOF; with none nothing is written or shut. |
| `max_bytes` / `maxBytes` | 65536 | 1 to 1048576. An answer one byte longer fails `too_large`. |
| `timeout_ms` / `timeoutMs` | 5000 | 1 to 60000, and never past what is left of the run's own deadline. It covers the whole exchange: connect, write, read to EOF. A server that never answers, or answers and never closes, fails `timeout`. |

A failed exchange is not a raise in Lua: it returns `nil, message, code`
(`connect_failed`: nothing listens there or the connect was refused;
`timeout`; `too_large`; `io_error`). In JS the promise rejects with an Error
whose `code` is one of those. Refusals raise / throw before anything is
dialled, coded as everywhere in Hull: `denied` (no entry admits the path, or it
runs through a symbolic link; JS adds an own `path`), `busy` (16 exchanges in
flight on the VM, or the request and answer buffers would take the VM's
off-heap copies past its heap limit), `wait_refused` (a transaction is open,
middleware, the app's top level). Each call is charged a floor before the dial
and 1 unit per 8 bytes of request and answer.

`exchange` does not check the socket file's owner or mode; an app that must
trust them checks them before the call. Kernel sandbox: on macOS Seatbelt
allows `network-outbound` to exactly the declared sockets, a `*` entry as a
regex that admits one component not starting with `.`; on Linux the `unix`
promise allows `AF_UNIX` and Landlock cannot restrict `connect(2)` by path, so
there Hull's check is the boundary. `hull inspect` lists the entries, marking
an absolute one.

**Windows.** Not supported: on a Cosmopolitan build running on Windows, an app
that declares `net.unix_socket.paths` refuses to start, with "hull/net/unix-socket
is not supported on Windows". Windows 10 1803+ has `AF_UNIX`, but Hull has not
verified Cosmopolitan's socket and connect over it, the entry rules are POSIX
paths, and no kernel sandbox applies there; a clear refusal at load is better
than calls that fail at run time.

### Outbound HTTP timeout (`hull/http-client`)

Every outbound request - the async `http.async.get` / `post` / `put` / `patch` /
`delete` / `request` and the sync `http.get` / `post` / `put` / `patch` /
`delete` / `request` - runs under **one
deadline for the whole request**: connect, TLS handshake, sending the body,
receiving the response, and every redirect hop all count against it. It is not a
per-read, idle or per-hop timeout: a redirect hop gets only what is left of the
deadline (Keel restarts its own timer per hop; Hull hands the sync client the
remainder before each hop, and on the async path arms its own deadline - in a
request handler and in a timer, WebSocket callback or `app.main` alike). At most
**5** redirect hops are followed (`HL_HTTP_MAX_REDIRECTS`), each checked against
`manifest.hosts`.

The module has no `fetch` member in either runtime: this document's
`http.fetch` is shorthand for the non-blocking `async.*` calls. In Lua they are
`require("hull.http-client").async.*`; in JS, `import { httpClient } from
"hull:http-client"`, then `httpClient.async.request` / `get` / `post` / `put` /
`patch` / `delete` (each returns a Promise) and the blocking `httpClient.get`
/ ... / `request`.

**DNS is not interrupted by the deadline.** Both paths resolve the host with a
blocking `getaddrinfo` (the async client too: Hull uses the system resolver, which
the kernel sandbox permits, and that call runs on the event-loop thread). The time a
lookup takes counts against the deadline, but a stalled resolver blocks the loop
until the system resolver's own timeout gives up (glibc: `options timeout:N
attempts:N` in `resolv.conf`).

| Setting | Lua | JS | Effect |
|---|---|---|---|
| Default | - | - | 30 000 ms (`HL_HTTP_DEFAULT_TIMEOUT_MS`) |
| App-wide (manifest) | `http = { timeout_ms = N }` | `http: { timeoutMs: N }` | Replaces the default for every call |
| Per call | `opts.timeout_ms = N` | `opts.timeoutMs = N` | Overrides the manifest for that call |

```lua
app.manifest({ modules = { "hull/http-client@1" }, hosts = { "api.example.com" },
               http = { timeout_ms = 5000 } })
local http = require("hull.http-client")
local r = http.async.get("https://api.example.com/report", { timeout_ms = 120000 })
```
```javascript
app.manifest({ modules: ["hull/http-client@1"], hosts: ["api.example.com"],
               http: { timeoutMs: 5000 } });
const r = await httpClient.async.get("https://api.example.com/report", { timeoutMs: 120000 });
```

- **Ceilings (clamped, not refused):** the effective value - per-call or manifest -
  is clamped to **600 000 ms (10 min)** for the async `http.async.*` calls
  (`HL_HTTP_FETCH_MAX_TIMEOUT_MS`) and to **60 000 ms (60 s)** for the sync calls
  (`HL_HTTP_SYNC_MAX_TIMEOUT_MS`), because a sync call blocks the event loop for its
  whole duration. Prefer `http.async.*` for anything slow.
- **Invalid values:** a per-call option that is not a positive number (`0`, a
  negative, a string, `NaN`, a table; in Lua also a non-integer) raises
  `opts.timeout_ms must be a positive integer` (Lua) / a `TypeError`
  `opts.timeoutMs must be a positive number` (JS) before the request starts. `nil` /
  `undefined` / `null` mean "not given". In the manifest, like the `wasm` limits, a
  value that is not a number of at least 1 is ignored (the 30 s default applies).
- **On timeout** the call fails like any other transport error: the sync calls raise
  / throw `http.get failed: ...`; `http.async.*` resolves to `nil` (Lua) / `undefined`
  (JS) - the same as a refused connection.
  A host `manifest.hosts` does not admit is not a transport error: every call
  raises / throws coded `denied` before anything is sent ([Runtime refusal
  codes](#runtime-refusal-codes)).
- **Opts go third on `post` / `put` / `patch`** (sync and `http.async.*`): the
  second argument is the body. With no body, pass `nil` / `undefined` there -
  `http.post(url, nil, { timeout_ms = 5000 })`. An opts table in the body's place
  raises `body must be a string or nil` (Lua) / a `TypeError` `body must be a
  string, ArrayBuffer or typed array` (JS); before audit 44 Lua dropped it, and its
  headers and timeout, without a word.

### Streamed responses (`http.async.stream`) and `hull/sse-client`

`http.async.stream(method, url, opts?)` (JS `httpClient.async.stream`) hands the
response over as it arrives: it resolves as soon as the status and headers are in,
and the body is then read chunk by chunk while the request is still running - a
Server-Sent Events feed, a long download, a model's token stream. It takes the
`http.async.request` options plus `idle_timeout_ms` / `idleTimeoutMs`, `life_ms` /
`lifeMs`, `max_bytes` / `maxBytes` and `buffer_bytes` / `bufferBytes`.

```lua
local http = require("hull.http-client")
local res, err, code = http.async.stream("GET", "https://api.example.com/feed",
    { headers = { accept = "text/event-stream" } })
if not res then error(err) end            -- nil, message, code
print(res.status, res.headers["content-type"])
while true do
    local chunk, e, c = res.read()        -- a string; nil at the end
    if not chunk then if e then error(e) end break end
end
```
```javascript
const res = await httpClient.async.stream("GET", "https://api.example.com/feed",
    { headers: { accept: "text/event-stream" } });
for await (const chunk of res) { /* ArrayBuffer */ }
// or: await res.read() (ArrayBuffer | null), await res.readText() (string | null)
```

- **Time.** `timeout_ms` bounds the request up to the response headers (the
  manifest's `http.timeout_ms`, else 30 s; clamped to 10 min). After the headers,
  `idle_timeout_ms` bounds the gap between two arrivals (default 60 s, at most
  1 h). `life_ms` / `lifeMs` bounds the whole stream from its start, headers
  included (default 10 min, the `http.fetch` ceiling; a larger value up to 24 h is
  taken, above it clamped; 0, a negative value or a non-integer (Lua) / non-number
  (JS) is refused): past it the stream ends with code `life` once the buffered
  bytes are read. A relay holds one of the VM's in-flight slots for as long as its
  stream runs: Hull does not yet notice a client that hung up while its handler
  waits on a stream, so a relay of an upstream that keeps sending holds its slot
  until `life_ms` (audit 52). Each read is its own run, so the run watchdog
  applies to the code between reads, not to the stream.
- **A slow reader.** Unread bytes are held up to `buffer_bytes` (default 1 MiB,
  32 KiB to 16 MiB, held on the VM's off-heap total). Once the buffer is nearly
  full, Hull stops reading the connection, so the server is held back by TCP flow
  control; reads that drain it to half full let the rest in. A slow reader gets
  the whole body, however large, and a stream held back this way is not idle (the
  idle timer starts again when reading resumes). `life_ms` still bounds the whole
  stream.
- **Errors.** A failure before the headers: Lua returns `nil, message, code`, JS
  rejects. A call refused before anything starts - a bad argument or option (the
  numeric options take integers), an admission refusal (`busy`), a host not
  admitted (`denied`), a wait refused (`wait_refused`) - throws from the call in
  JS rather than rejecting, as `http.fetch` does. After them, the read that reaches the failure (once the bytes before it
  were read) returns `nil, message, code` (Lua) / throws an `Error` with an own
  `code` (JS): `timeout` (no headers in time), `idle`, `life`, `too_large`
  (the body passed `max_bytes`), `closed` (after `close()`), `io_error` (connect,
  TLS, a broken connection, a malformed response). A host `manifest.hosts` does
  not admit is refused coded `denied` before anything is sent, as for `http.fetch`.
- **Limits.** No redirects: a 3xx is the response. A stream counts as one of the
  VM's 64 requests in flight while its request runs (refused `busy` past it; at
  the cap both runtimes collect garbage once and look again before refusing).
  Once a read has returned the end or the error, the stream gives back its slot
  and its buffer right there: later reads return the end (or the same error)
  again, and `close()` changes nothing. One read at a time per stream (a second
  concurrent read is refused `busy`). `close()` (JS: also leaving a `for await`
  early) stops the request; a dropped response is closed when it is collected (in
  JS, never while a read on it is waiting: `await (await stream(...)).read()` is
  fine), and the runtime closes every open stream at shutdown. In a request
  handler, the request waits while a read does, as with `http.fetch`. The integer
  options take numbers only: a numeric string is refused.
- **Text (JS).** `readText()` returns whole characters: it waits rather than
  return `""` while only part of a character has arrived, and returns `null`
  only at the end. Bytes it holds back for a split character are returned first
  by a following `read()`.

`hull/sse-client` parses an event stream (the HTML standard, "Server-sent events")
from such a response. Declare `"hull/sse-client@1"`; it admits `hull/http-client`.

```lua
local sse = require("hull.sse-client")
for ev in sse.events(res) do              -- raises { code, message } on a stream error
    print(ev.event, ev.id, ev.data)       -- event defaults to "message"; ev.retry
end
```
```javascript
import { sseClient } from "hull:sse-client";
for await (const ev of sseClient.events(res)) console.log(ev.event, ev.id, ev.data);
```

`ev.id` is the last event id seen on the stream (send it as `Last-Event-ID` when
reconnecting), `ev.retry` the reconnection time in ms the server last set with a
`retry` field (kept across events, as the standard says, so a `retry` sent on its
own is not lost; a value past 2^53 - 1 is ignored), or nil / null. An event with
an empty `event` field is a `"message"`. An event the stream ended inside is
dropped. `sse.parser(opts)` / `sseClient.parser(opts)` is the parser alone:
`feed(text)` returns the events the text completes, `finish()` ends the input.
A CR ends its line at once, also at the end of a chunk; a byte-order mark split
across chunks is still skipped.

- **Closing.** `events()` closes the stream when it reaches the end or an error.
  Leaving the loop early closes it too: in Lua `events()` returns a to-be-closed
  fourth value, so a generic `for` that is left by `break`, `return` or an error
  closes the stream; in JS the iterator's `return()` does. JS `next()` calls made
  before the previous one settled wait their turn (one read at a time).
- **Errors.** A read that fails raises (Lua) a coded error table: `err.code` is
  the read's code (`idle`, `life`, `too_large`, `closed`, `io_error`, ...),
  `err.message` its message, `tostring(err)` `"sse-client: <message> (<code>)"`;
  JS throws the read's own `Error` (its `code`). A runtime refusal (`[hull:busy]`,
  `[hull:wait_refused]`) passes through unchanged.
- **Size.** One event is capped: its pending line plus the data it gathered may
  not pass `max_event_bytes` / `maxEventBytes` (an option of `parser()` and
  `events()`, default 1 MiB; JS counts UTF-16 code units). Past it the parser
  raises / throws with code `too_large` (`events()` closes the stream first), and
  a parser that did is spent. A line
  split over many chunks is scanned once and its pieces kept as a short tower
  of strings (O(n log n) copying, even fed a byte at a time).

### Runtime refusal codes

An async op the runtime refuses to START is not a remote failure, and its error
says so with a stable code (audit 35) - test the code, never the message text:

| Code | Raised when | Meaning |
|---|---|---|
| `wait_refused` | a wait is attempted with a transaction open on a connection, in middleware (JS), while `req.multipart()` is parked (JS), outside a handler / task / `app.main` (Lua), or while the runtime shuts down (Lua) | the call is in the wrong place: a bug in the caller |
| `busy` | an admission cap of this VM is full: 64 `http.fetch` / `http.async.*` requests in flight (`HL_HTTP_MAX_INFLIGHT`), the SMTP admission cap (`max(1, floor(W/2))` sends in flight), the VM's off-heap copy total (a `db.async` / `worker.dispatch` / `smtp.send` / `http.fetch` / `compute.async` / `compute.stream` / `gpu.*` copy that would pass its heap limit), 64 live `ws.connect` clients, 256 open blob readers / writers | local and transient: nothing was sent, a later call may be admitted |
| `denied` | the URL's host is not admitted by `manifest.hosts`: `http.fetch` / `http.async.*`, the synchronous `http.*` calls and `ws.connect` (platform gap 3; a redirect to such a host is still reported by the request's own error) | the manifest said no: nothing was sent, and the same call will be denied again. Not an admission refusal - the stdlib counts it as a failure (outbox counts the attempt) |

- **JS:** the thrown `Error` has an own `code` property: `e.code === "busy"`.
  A `denied` error also has an own `host` (the refused host). Its message is
  `"<call>: host '<host>' is not in manifest.hosts"`, and when an allowlist entry
  is a `"$VAR"` whose variable is unset or empty, it adds `(its entry $VAR names
  an unset variable)` - the usual reason a host an app meant to allow is refused.
- **Lua:** the error string starts with `"[hull:<code>] "` (no `chunk:line:`
  prefix in front): `tostring(e):match("^%[hull:([%w_]+)%] ")`. Match it at
  the start only - a remote message can contain the text.

The messages are unchanged apart from Lua's prefix. The stdlib follows the same
rule: `hull/web/pwned` re-raises a refusal instead of failing open, and
`outbox.flush` gives the claim back without counting an attempt.

```javascript
try { await httpClient.async.get(url); }
catch (e) { if (e.code === "busy") return res.status(503).header("Retry-After", "1").json({ error: "busy" }); throw e; }
```
```lua
local ok, r = pcall(http.async.get, url)
if not ok and tostring(r):find("^%[hull:busy%] ") then
    return res:status(503):header("Retry-After", "1"):json({ error = "busy" })
end
```

### Stuck runs: the VM thread (`--vm-thread`, `limits.vm_thread`)

Every run has a wall-clock deadline (`--max-run-ms`, default 60 s; app.main
10 min) that stops it at its next instruction / call. A single native call
that does not look at the deadline - an engine builtin doing uncharged work, a
long synchronous capability call - runs to its end, and without the VM thread
it holds the whole server meanwhile. Turn the VM thread on to bound that to the
one request:

```lua
app.manifest({
    modules = { "hull/http-server@1" },
    limits = { vm_thread = true,             -- default false (off)
               vm_thread_grace_ms = 1000,    -- past the deadline before abandoning
               vm_thread_ceiling_ms = 60000 },-- stuck this long: exit (status 75)
})
```
```javascript
app.manifest({
    modules: ["hull/http-server@1"],
    limits: { vmThread: true, vmThreadGraceMs: 1000, vmThreadCeilingMs: 60000 },
});
```

Or from the command line: `--vm-thread`, `--vm-thread-grace-ms MS`,
`--vm-thread-ceiling-ms MS` (`0` = never exit), or `HULL_VM_THREAD=1` in the
environment. In a built binary the two limits are taken only as
`--hull-vm-thread-grace-ms` / `--hull-vm-thread-ceiling-ms`. The command line
wins over the manifest. Serve mode only (`app.main`, `hull test` and
`hull agent` run as before).

With it, handlers, middleware, SSE / WebSocket callbacks, timers and every
resumed wait run on a dedicated VM thread, one at a time as before (nothing in
app code changes: no concurrency, same ordering). When a run is still going
`grace` past its deadline:

- the request that started it is answered `503 Service Unavailable`
  (`Retry-After: 1`) and its connection closed - at once on a plaintext
  HTTP/1.x connection, when the run returns on a TLS / HTTP/2 one;
- every new connection is answered 503 until the run returns (plaintext
  listener; on a TLS listener new clients wait), and requests on connections
  already open wait;
- when the native call returns, the run is failed (it never continues past
  the call: whatever it would have written is dropped) and the server serves
  normally again;
- if it has not returned after the ceiling (counted from the abandonment), the
  process exits with status 75 so a supervisor restarts it. A SIGTERM during
  that time exits after `--drain-timeout`.

Each abandonment and recovery is logged (`[hull:vm-thread] run abandoned ...`,
`... returned after N ms in standby; serving again`). `--max-run-ms 0` (no
deadline) disables abandonment. Cost: every entry is handed between two
threads (about 15 us), which roughly halves the throughput of a trivial
handler and is noise for one doing real work.

### Structured log records (`log.record`)

`log.info` / `warn` / `error` / `debug` write a log line with a time, a level
and an `[app]` tag in front. For a log a program reads (one JSON object per
request, stored by journald and read with `journalctl -u app -o cat | jq`),
`log.record` writes the object itself as ONE line on stderr, with no prefix:

```lua
local log = require("hull.log")       -- manifest: "hull/log@1"
log.record({ event = "request", path = req.path, status = 200, ms = 12.5 })
-- {"event":"request","ms":12.5,"path":"/v1/chat","status":200}
```

```javascript
import { log } from "hull:log";
log.record({ event: "request", path: req.path, status: 200, ms: 12.5 });
// {"event":"request","path":"/v1/chat","status":200,"ms":12.5}
```

Hull encodes the JSON in C; no app code runs while it does (no `__index`,
`__pairs` or `__tostring` in Lua; no getter, `toJSON` or Proxy trap in JS).

| | Lua | JavaScript |
|---|---|---|
| The record | a table that is an object (an empty table is `{}`) | a plain object (`{}`, a class instance, `Object.create(null)`) |
| Objects | string keys only, written sorted | own enumerable string keys, in their order; an `undefined` property is left out |
| Arrays | a table with keys exactly `1..#t` (a nested empty table is `[]`) | an array; a hole or `undefined` is `null` |
| Numbers | integers as integers; NaN / inf as `null` | as `JSON.stringify` writes them; NaN / Infinity as `null`; a BigInt as its digits |
| Refused | a function, userdata, coroutine; a table mixing array and string keys | a function, symbol, accessor, Proxy, Date, Map or any other non-plain object |

Strings are written as valid JSON whatever their bytes: every control
character (C0, DEL and the C1 range U+0080-U+009F) is a `\u` escape, and each
byte that is not part of well-formed UTF-8 (a JS lone surrogate included) is
`�`. The line holds no raw control byte, so it is also safe on a
terminal.

Limits: at most 65536 bytes of JSON, 65536 values (and keys) visited and 32
levels of nesting; a cycle is refused. Past a limit, or for a refused value,
the call raises (JS: `TypeError`, or `RangeError` for the size) and writes
nothing. Each call is charged to the run's budget like a log record (the
call and record floors, plus 1 unit per 8 bytes and 1 per value).

The record is written under the log lock, so it never interleaves with
another log line, even from a worker thread. It is filtered as an INFO
record: `-l warn` / `-l error` hide it as they hide `log.info`; the default
level and `-l debug` / `--verbose` show it, always bare. Under `hull test`
and other `hull` subcommands it is shown where an `[app]` record is, except
in the window where `hull build` evaluates the app's top level to read its
manifest: there it is never printed, `--verbose` included (a bare line
cannot carry the `[build-eval]` tag).

### Outbound SMTP (`smtp.send`, model-2 async)

`smtp.send(msg)` delivers mail over the Keel-v3 transport. Under an active server
event loop it runs the **model-2** path: the SMTP conversation executes on a bounded
worker thread while the request coroutine/Promise suspends, so a slow peer never
blocks the loop. Full design: [docs/smtp_keel_slice2c_plan.md](smtp_keel_slice2c_plan.md).

- **Lua:** `local r = smtp.send(msg)` yields transparently and resumes with the
  `{ ok, error }` table. **JS:** `const r = await smtp.send(msg)` - it returns
  a `Promise` resolving to `{ ok, error }` (including immediately-resolved
  validation failures); it throws only on a programming error (bad argument
  type) or a runtime refusal (`busy` / `wait_refused`, below), never on an SMTP
  failure. There is no `smtp.async.send`; `send`
  IS the async entry. The stdlib `hull/email` provider `await`s it (see
  `stdlib/js/hull/email.js`).
- **No active loop** (`app.main` CLI, in-process test harness): the same call runs
  synchronously on the calling thread (Lua returns the table; JS returns an
  already-resolved Promise). This is the ONLY synchronous path; the runtime never
  falls back to synchronous execution from an active loop.
- **Admission cap.** Concurrent SMTP worker jobs are capped at `max(1, floor(W/2))`
  for a pool of `W` workers (`--workers`), always leaving >= 1 worker for db /
  compute. When the cap is reached, `send` is refused promptly (never runs on the
  loop thread): it RAISES (Lua) / THROWS (JS) the `busy` runtime refusal (see
  "Runtime refusal codes") and audits `schedule:cap_reached`. Nothing was sent; a
  later call may be admitted. (Before audit 36 it returned
  `{ ok = false, error = "connect_failed" }`, indistinguishable from a peer that
  could not be reached - an app that checked only the result now gets an error
  and should catch it: Lua `pcall`, JS `try` / `catch`, then test the code.)
- **Terminal audit tags** (with `--audit`): a post-resolution operation-deadline
  expiry keeps the public `connect_failed` token but audits
  `terminal:post_resolution_deadline`; a shutdown-swept in-flight op audits
  `terminal:cancelled`; a transport that could not confirm detachment audits
  `teardown:leaked`. Exactly one completion record per send.
- **Host allowlist.** `msg.host` must be in `manifest.hosts` (same matcher as
  `http.fetch` / `ws.connect`); a denied host is audited `result:denied` before any
  submit. **STARTTLS/implicit TLS** verify the chain + hostname against the embedded
  CA bundle and fail closed (no plaintext fallback).

### Background Timers

`app.every()` and `app.daily()` register repeating timer callbacks that run on the event loop thread. Timer callbacks support the full async runtime (`hull.sleep()`, `http.fetch()`, `db.*`).

**Lua:**
```lua
-- Repeating interval (milliseconds, minimum 100ms)
app.every(5000, function()
    session.cleanup()
end)

-- Async operations work inside timers
app.every(30000, function()
    outbox.flush()  -- makes HTTP requests
end)

-- Return false to self-cancel
app.every(1000, function()
    local pending = outbox.flush()
    if pending == 0 then return false end
end)

-- Daily at wall-clock time (UTC by default)
app.daily("02:00", function()
    outbox.cleanup(86400 * 30)
end)

-- Daily at local time
app.daily("02:00", function()
    inbox.cleanup()
end, { localtime = true })
```

**JavaScript:**
```javascript
app.every(5000, () => { session.cleanup(); });

app.every(30000, async () => { await outbox.flush(); });

app.every(1000, () => {
    const pending = outbox.flush();
    if (pending === 0) return false;  // self-cancel
});

app.daily("02:00", () => { outbox.cleanup(86400 * 30); });
app.daily("02:00", () => { inbox.cleanup(); }, { localtime: true });
```

**Constraints:**
- Minimum interval: 100ms (enforced, prevents tight loops)
- No `req`/`res`. These are background tasks, not request handlers
- Errors are logged but don't stop the timer (re-schedules regardless)
- One invocation at a time. If a callback is still running (async yield), the next tick is deferred
- Return `false` to stop the repeating timer
- `app.daily("HH:MM")` defaults to UTC. Pass `{ localtime = true }` for local time

**Implementation:** Timer callbacks fire via Keel's `kl_timer_add` min-heap. Self-re-adding callbacks give repeating behavior. Async operations use "detached" mode. `HlAsyncCtx` with `detached=1` resumes via `hl_async_ctx_resume_detached()` instead of `kl_async_complete()`.

### Concurrent work (`hull.async`, `hull.gather`, `hull.map`)

Everything a Hull program does runs on one event loop, and a coroutine that
waits (network, a worker-pool job, `hull.sleep`) lets the others run. These
start work concurrently and wait for it - most usefully from `app.main`,
which is otherwise one coroutine doing things in turn.

**Lua:**
```lua
local t = hull.async(function(url) return fetch(url) end, url)  -- a task
local body = t:wait()          -- its return values, or its error raised
t:done()                       -- finished yet?

local a, b = hull.gather(      -- a fixed set; first results, in order
    function() return fetch(x) end,
    function() return fetch(y) end)

local up = hull.map(hosts, function(host, i)   -- a list, at most `limit` at once
    local c = assert(ssh.connect{ host = host, user = "deploy", key = key })
    local r = c:exec("uptime")
    c:close()
    return r.stdout
end, { limit = 8 })            -- default 16; math.huge for no cap
```

**JS:** Promises already give tasks; for a gather that waits for every one use
`Promise.allSettled` (`Promise.all` rejects at the first failure and leaves the
rest running). The bounded fan-out is
`await hull.map(items, async (item, i) => ..., { limit: 8 })` (default 16,
`Infinity` for no cap). This works in a route handler too: every Hull op the
handler's own code starts - before or after an `await` - belongs to its
request, which is answered when the handler completes, however many ops are
in flight at once (the first one holds the connection; the rest run detached
until the run is done). An op still running when the handler has completed
(not awaited) resumes with the request over: its `res` is closed.

- **Failures:** `gather` and `map` let every item finish, then raise the
  first failure (by position) with all of them attached: `err.errors[i]`
  (JS: `e.errors[i]`, sparse). `tostring(err)` / `e.message` is the first
  one's message. There is no fail-fast: nothing in flight can be abandoned
  halfway, and its own timeout already bounds it. A Lua function that raised
  no value (`error()`) appears in `errors` as `"(error with no value)"`.
- **Items (Lua):** `map` takes `items[1..items.n]` when the list has an `n`
  (as `table.pack` makes), else `items[1..#items]`. `results` is a plain
  list (it encodes as JSON); where `fn` returned nil it has a hole.
- **Where you can wait:** `task:wait()`, `gather`, `map` and `hull.sleep` wait
  only in a handler, a task, or `app.main` - not while a module loads, inside a
  C callback such as `string.gsub` or `table.sort`, or in a coroutine the app
  created itself. There they raise at once.
- **Concurrency, not parallelism:** tasks overlap while they wait; CPU-bound
  Lua does not get faster. `compute.async` / `db.async` fan-out does use the
  worker pool's threads.
- **One connection per task:** an SSH connection (or anything else that parks
  per coroutine) is used by the task that opened it; from another task while
  one waits it is `busy`.
- **Budgets:** each task starts with its own instruction limit, like a timer
  callback, counted over the task's whole run (waiting does not top it up).
- **`app.main` returning with tasks unjoined** ends the process and abandons
  them, with a WARN saying how many - join what you start. In an app that
  serves routes, `app.main` returning 0 does not end the process, so its tasks
  keep running.

`tui.async(fn)` stays fire-and-forget. Design:
[task_join_design.md](task_join_design.md).

### SSH client (`hull/ssh`)

An SSH-2 client in both runtimes: exec, SFTP, a WebSocket-relay tunnel,
host-key trust stores. The full guide is [ssh.md](ssh.md); this section is the
API in each runtime and how the two line up.

Both clients are the same design over the same capability layer. The grants
(`manifest.ssh.connect` / `ssh.tunnel`), the relay's TLS, the dial and its
clamp (`HL_SSH_CONNECT_MS_MAX`), the per-process live-stream cap
(`HL_SSH_MAX_LIVE_STREAMS`, 32: `too_many_streams`) and the stream's waits are
decided in C (`hl_cap_ssh_open`, `cap/net_stream.c`), so a runtime cannot
decide them differently. The protocol itself is stdlib code, written twice
(`stdlib/lua/hull/ssh/`, `stdlib/js/hull/ssh/`), each the line-for-line twin of
the other, with the same suites.

**Lua:**
```lua
local ssh = require("hull.ssh")
local conn, err = ssh.connect{ host = "build.internal", user = "deploy",
                               key = fs.read("id_ed25519"), trust = trust }
if not conn then return err.code end
local r = conn:exec("uname -a", { timeout_ms = 30000 })   -- { status, signal, stdout, stderr }
conn:close()
```

**JS:**
```javascript
import { ssh } from "hull:ssh";
try {
    const conn = await ssh.connect({ host: "build.internal", user: "deploy",
                                     key: fs.read("id_ed25519"), trust });
    const r = await conn.exec("uname -a", { timeoutMs: 30000 });   // { status, signal, stdout, stderr }
    conn.close();
} catch (e) {
    // e.code: "host_unknown", "auth_failed", "denied", "timeout", ...
}
```

| Lua | JS | Notes |
|-----|----|-------|
| `require("hull.ssh")` | `import { ssh } from "hull:ssh"` | The manifest declares `"hull/ssh@1"` in both; it admits hull/crypto, hull/encoding, hull/fs and hull/time (the transport's deadline clock). |
| `ssh = { connect = { hosts, ports, users }, tunnel = { hosts, ports } }` | `ssh: { connect: { hosts, ports, users }, tunnel: { hosts, ports } }` | The same grant, read by each runtime's manifest extractor into one `HlManifestSsh`. Ports are integers. |
| `ssh.connect(opts)` -> conn \| `nil, err` | `await ssh.connect(opts)` -> conn, or rejects | Options camelCase: `timeout_ms` -> `timeoutMs`, `keepalive_ms` / `keepalive_max` / `idle_ms`, `passphrase_env` -> `passphraseEnv`, `on_banner` -> `onBanner`, `tunnel.tls_hostname` -> `tlsHostname`, `tunnel.destination_header` -> `destinationHeader`. `port`, `timeoutMs` and `tunnel.port` must be integers (`Number.isInteger`), as Lua's `math.type`. |
| `ssh.load_key(text, opts)` | `ssh.loadKey(text, opts)` | Synchronous. A refusal raises / throws with `code` (`passphrase_required`, `bad_passphrase`, `unsupported_key_type`). |
| `ssh.memory_store(seed)`, `ssh.file_store(path, opts)`, `ssh.kv_store(kv, opts)` | `ssh.memoryStore(seed)`, `ssh.fileStore(path, opts)`, `ssh.kvStore(kv, opts)` | A trust store is `{ get, put, forget, revoked?, entries }`; JS awaits each call, so a store may be synchronous or return a Promise. |
| `ssh.accept_host(trust, host, blob, port)` -> `true` \| `nil, err` | `await ssh.acceptHost(trust, host, blob, port)` -> `true` | `already_trusted`, `host_key_invalid`, `host_revoked`, `store_failed` reject. |
| `ssh.forget_host(trust, host, port)` | `await ssh.forgetHost(trust, host, port)` | |
| `ssh.fingerprint(blob)` | `ssh.fingerprint(blob)` | `SHA256:...`, as `ssh-keygen -l` prints. |
| `conn:exec(cmd, opts)` | `await conn.exec(cmd, opts)` | `on_stdout` / `on_stderr` -> `onStdout` / `onStderr` (may be async), `max_output` -> `maxOutput`, `timeout_ms` -> `timeoutMs`; `stdin` is bytes (128 KiB cap) or a source function (sync or async) returning chunks until null / "". A non-zero exit is `r.status`, not an error. |
| `conn:sftp(opts)` | `await conn.sftp(opts)` | `reply_timeout_ms` -> `replyTimeoutMs`. |
| `conn:rekey()` | `await conn.rekey()` | |
| `conn:stats()` | `conn.stats()` | `{ rekeys, authKey, bytesSent, bytesReceived, packetsSent, packetsReceived, rekeyDue }`. `authKey` is a 0-based index into `keys` (Lua's `auth_key` is 1-based). |
| `conn:negotiated()`, `conn:fingerprint()`, `conn:close()` | `conn.negotiated()`, `conn.fingerprint()`, `conn.close()` | `negotiated()` keys camelCase (`cipherC2s`, `hostKey`, ...). |
| `sftp:list(path)` -> `entries, refused` | `await f.list(path)` -> `{ entries, refused }` | One object for Lua's two values. |
| `sftp:read/write/stat/lstat/mkdir/rmdir/remove/rename/chmod/setstat/realpath/open/close` | `await f.read(...)` etc. | Same arguments, same results. |
| `file:read/write/stat/close`, `file:seek/tell` | `await file.read(...)` etc.; `file.seek` / `file.tell` synchronous | |
| err `{ code, detail, errno, fingerprint, stored_fingerprint, key_blob, methods, key, status }` | `e.code`, `e.detail`, `e.errno`, `e.fingerprint`, `e.storedFingerprint`, `e.keyBlob`, `e.methods`, `e.key`, `e.status` | Every Lua `(nil, err)` is a rejection in JS. `e.key` (which entry of `keys` failed to load) is 0-based. `errno` (a `connect_failed` whose dial itself failed: the socket error's symbolic name, `"EHOSTUNREACH"`) is the same string in both; see [ssh.md §10](ssh.md#10-error-codes). |
| a runtime refusal raised as `"[hull:wait_refused] ..."` / `"[hull:busy] ..."` | thrown unchanged, `e.code` `wait_refused` / `busy` | For example, a connect or exec inside a database transaction. Never wrapped as `io_error` in either runtime. |
| an error raised by the app's own callback | thrown unchanged | Not a connection failure. |
| peer text (a banner, an exit-signal message) is UTF-8 bytes, controls stripped | the same text, **decoded** (one character per code point), controls stripped | A kept character as byte-string code units would be UTF-8-encoded again when logged, and its continuation bytes would read as C1 controls. |
| an SFTP `size` is an integer | a number, or `null` past 2^53 - 1 | A JS number cannot hold it exactly; one such entry no longer fails a whole `list`. |
| `max_output` | `maxOutput`: a non-negative integer, else `bad_argument` | `0` is a 0-byte cap in both. |
| `tunnel.headers` entries are strings | must be primitive strings (a TypeError otherwise) | A `String` object or an object with `toString` is refused: it would have been turned into text, line breaks and all, past the CR / LF check. |
| bytes are Lua strings | bytes are **byte strings** (one code unit 0..255 per byte); inputs also take an `ArrayBuffer` / typed array | Key text, `stdin`, the command, SFTP paths and data, `keyBlob`. A string with a character above 0xFF is a TypeError: pass text through `encoding.utf8.encode` (and output through `encoding.utf8.decode`). Outputs (`stdout`, `stderr`, chunks, SFTP reads) are byte strings. |

Only representation differs (camelCase, 0-based indices, rejections, byte
strings). The JS client adds no capability the Lua one lacks. `crypto.gcmSeal`
/ `gcmOpen` / `aes256ctr` / `chacha20` / `poly1305` / `bcryptPbkdf` /
`bcryptPbkdfEnv` are the JS twins of the Lua primitives the protocol composes.
The test seams (`opts.crypto`, `opts.openStream`) are as in Lua, and the
transport seam is the internal `hull:_test_hooks` hook.

### WASM Compute Plugins

Hull supports compute-only WASM plugins for CPU-intensive pure functions. Plugins have no I/O. They transform input bytes to output bytes inside isolated WASM linear memory with gas-metered execution.

**Directory convention:** Place `.wasm` files in `app_dir/compute/`. Module name = filename without extension (e.g. `compute/score.wasm` → `"score"`).

**Lua API:**
```lua
compute.available()                     -- boolean (WASM runtime initialized?)

-- Synchronous call (gas-limited, blocking)
local output, err = compute.call("score", input_bytes, {
    max_input  = 64 * 1024,    -- 64 KB (optional, has defaults)
    max_output = 64 * 1024,    -- 64 KB
    gas        = 10000000,     -- 10M instructions (interpreted code only)
    timeout_ms = 2000,         -- wall-clock bound, AOT included (default 10 s)
    heap       = 256 * 1024,   -- 256 KB WASM heap
})
if err then
    -- err: "not_found", "gas_exhausted", "timeout", "output_too_small",
    --       "input_too_large", "call_failed", "segments_in_use",
    --       "too_many_instances", "internal_error"
end

-- Async call (yields to event loop, request handler only)
-- Dispatches WASM execution to thread pool. Other requests served while running.
local r = compute.async.call("score", input_bytes, opts)
-- r.result = output string on success, r.error = error string on failure

-- Preload module into cache
compute.load("score")

-- Create a WasmBuffer from a string (for zero-copy chaining)
local buf = compute.buffer("input data")
```

**JavaScript API:**
```javascript
import { compute } from "hull:compute";

compute.available()                    // boolean

// Sync: Input: string or ArrayBuffer. Output: ArrayBuffer.
const output = compute.call("score", inputBytes, {
    maxInput: 64 * 1024,
    maxOutput: 64 * 1024,
    gas: 10000000,
    timeoutMs: 2000,
});

// Async: returns Promise. Dispatches to thread pool.
const buf = await compute.async.call("score", inputBytes, opts);

compute.load("score");

// Create a WasmBuffer from a string (for zero-copy chaining)
const buf = compute.buffer("input data");
```

**Buffers and the heap.** A `WasmBuffer` that owns its bytes (`compute.buffer`,
a `buffer = true` call whose output was copied, a GPU result) holds them
outside the VM heap, so the buffers a VM keeps alive together are held to its
heap limit: past it, making one more raises (after a full collection), and
`close()` gives the bytes back at once. `compute.buffer` charges its copy to
the instruction budget, 1 unit per 8 bytes (audit 18). A guest that reports
more output than `max_output` / `maxOutput` fails with `output_too_small`.

**Gas vs timeout - two different bounds.** `gas` is WAMR instruction
metering: exact, but it applies to the **interpreter only** - WAMR never
meters AOT code, and AOT is what `hull build` embeds when `wamrc` is present.
`timeout_ms` (`timeoutMs` in JS) is a **wall-clock** bound on the whole call,
instantiation included: a watchdog thread terminates the instance at the
deadline (`wasm_runtime_terminate`; WAMR patch 0007 makes interpreted code
poll for it every 4096 instructions and AOT code at every loop header), and
the call fails with `"timeout"`. It is the bound that holds for **every**
guest execution - AOT code, interpreted code, and the module's own start /
ctor functions, which run inside instantiation where gas never applied
(a module whose start function outlives the timeout at load is refused).
Default 10 s, maximum 1 h. Both are ceilings configured the same way: per call
(`gas`, `timeout_ms`), in the manifest (`wasm = { gas = N, timeout_ms = N }`,
JS `wasm: { gas, timeoutMs }`), and by the operator (`--wasm-gas N`,
`--wasm-timeout-ms N`); a per-call value may lower the ceiling, never raise
it. The ceilings apply on every entry point - the server, an `app.main`
program, `hull test` and `hull agent` - and to `compute.stream` and WASM
`db.udf` instances too. `compute.instance` takes `timeout_ms` / `gas` as its
per-call defaults: a call on the instance that sets neither uses them (the
ceiling still caps both). An AOT artifact without the stamp of Hull's patched
`wamrc` (an upstream / distro `wamrc`, or one older than patch 0007) has no
loop-header terminate check, so the runtime refuses it and runs the module's
`.wasm` in the interpreter instead (or fails to load it when there is no
`.wasm`), and `hull build` does not embed one - rebuild it with Hull's
`wamrc` (`hull tools install wamrc`).

**Sync vs Async:** Use `compute.call()` for fast/small computations (sub-ms) and in tests/timers. Use `compute.async.call()` in request handlers for expensive computations. It yields to the event loop so other requests are served concurrently. The async variant follows the same pattern as `db.async.query()`.

**Shared data segments**. `compute.segment()` loads named read-only data segments that all instances of a module can read at native speed via WAMR shared heaps:

```lua
-- Lua: load named segments for a module
compute.segment("routing", "graph", graph_bytes)       -- segment 0
compute.segment("routing", "landmarks", fs.mmap("landmarks.bin"))  -- zero-copy
compute.segment("routing", "grid", nil)                -- remove segment
compute.segment("routing", nil)                        -- remove all segments
-- Use normally. Segments auto-attached to every instance
local out = compute.call("routing", query)
```

```javascript
// JS
compute.segment("routing", "graph", graphBytes);
compute.segment("routing", null);                      // remove all
```

WASM plugins query segments via `host_call(0x02, segment_id, sub)`:
- `host_call(0x02, seg_id, 0)` → WASM address of segment (0 if not loaded)
- `host_call(0x02, seg_id, 1)` → size of segment
- `host_call(0x02, -1, 0)` → total segment count

Segments are page-aligned mmap regions in the high end of WASM32 address space. Up to 16 segments per module, 3 GB total, each at most 1 GiB (WAMR's shared-heap limit; a larger one is refused with `"segment_too_large"` and leaves the loaded segments as they were - audit 15). Adding/removing segments drains the instance pool. A segment change is refused with `"segments_in_use"` while an instance outside the pool still holds the module's segments - a live `compute.instance`, or a zero-copy `WasmBuffer` result not yet closed / collected - so close those first (load segments at startup, before dispatching work). An instance that was out of the pool across a change is destroyed when released, never pooled with the old segments. At most 128 instances may hold one module's segments at once (`"too_many_instances"`): WAMR counts them in 8 bits.

**Mapped spans (per-invocation, zero-copy host-backed file windows).** Where `compute.segment` is module-scoped shared data, a **mapped span** attaches a host-`mmap`'d file window read-only to **ONE** `compute.call` and detaches on every exit path. It lets a WASM plugin scan/parse a very large file (OSM PBF, Parquet, raster, model blob) with **zero copy into linear memory** and kernel demand paging, reading it in place through ordinary bounds-checked loads with **no per-access host call**. Design: [docs/wasm_mapped_spans_design.md](wasm_mapped_spans_design.md); WAMR patch: [docs/wamr_patches.md](wamr_patches.md); worked example: `examples/mapped_spans/`.

Host side (Lua; JS is the camelCase parallel):
```lua
local fs, compute = require("hull.fs"), require("hull.compute")
-- fs.mmap(path) maps the whole file; {offset,length} maps a WINDOW (page
-- alignment handled internally, non-page-aligned offsets OK).
local w = fs.mmap("data.bin", { offset = 8195, length = 4096 })
local out, err = compute.call("spanreader", input, {
    spans = { { name = "source", buffer = w } },   -- attach RO for THIS call only
})
w:close()   -- refcounted borrow; safe to close while a borrower (image/gpu) lives
```

Guest side - the shipped SDK header `hull/wasm/span.h` (canonical
`templates/hull_span.h`, byte-synced to every example/fixture copy via
`tests/check_sdk_headers.sh`). The **same** source compiles natively for
differential tests + the benchmark:
```c
#include "hull_compute.h"
#include "hull_span.h"
HullSpan spans[HULL_SPAN_MAX];
int n = hull_span_setup(spans, HULL_SPAN_MAX);      // SPAN_INFO setup only: one count query + one query per span
int i = hull_span_find(spans, n, "source");
const void *w = (const void *)(hull_span_uptr)spans[i].base;
uint32_t v; hull_span_read_u32le(w, spans[i].len, off, &v);   // bounds-checked, inlineable
```
Typed accessors are read-only and cover `u8/i8`, `u16/u32/u64` + signed + `f32/f64`, each in LE and BE (`hull_span_read_*`); every read is overflow-safe (`hull_span__fits`) and returns `HULL_SPAN_ERR_RANGE` rather than reading OOB. **Store accessors / writable spans are a deliberately-deferred follow-up** - the initial cut is read-only.

Guarantees (all tested; see `tests/hull/cap/test_wasm_spans.c`, `tests/hull/test_span_sdk.c`, the `fuzz_span_sdk`/`fuzz_span_window` harnesses, and `tests/hull/cap/test_fs.c::mmap_window_demand_paging`):
- **No raw native pointer** reaches WASM: `spans[i].base` is a guest-domain address the WAMR guarded-subrange shared heap translates + bounds-checks; under AOT the read lowers to a cached-range check + a native load, no host trap per access.
- **Strict per-instance isolation**: a module can only address spans explicitly passed to its own invocation; it cannot manufacture an address reaching Hull memory, another module's private/mapped memory, or unrelated mappings. Cross-instance isolation is CI-gated.
- **Read-only at metadata AND OS page level**; a guest write to the mapped region traps recoverably (call fails), never crashes the host.
- **wasm32 windowing**: a `HullSpan` carries a 64-bit logical `foffset`, so a parser moves a window (≤ 1 GiB per window, `HL_FS_MMAP_MAX_WINDOW_BYTES`) through a file far larger than the 4 GiB WASM space without copying. **Memory64** allows whole-file spans (validated: `memory64_span_readback`).
- **Lifetime**: the `MappedBuffer` owns the mapping; a span borrows it. `buf:close()` while a borrower is alive defers the `munmap` (refcounted); a span never outlives its mapping (use-after-unmap is impossible). The detach-before-destroy ordering holds on all instance paths.

**Performance (measured, honest).** The **proven** properties are zero-copy and no-per-access-host-call. Throughput is **workload- and codegen-dependent, NOT universally near-native** - faster than the checked native baseline for wide/multi-pass reads, slower for record parsing, vectorization-sensitive for byte scans; shared-runner timings are informational (cross-run variance too high to gate). See the four-workload × four-impl benchmark ([docs/mapped_span_benchmark_design.md](mapped_span_benchmark_design.md), `make bench-mapped-span`) for the recorded numbers and the corrected claim.

**Plugin ABI:** Plugins must export `hull_process(in_ptr, in_len, out_ptr, out_max) -> bytes_written` and optionally `hull_version() -> int`. Single import: `env.host_call(opcode, ptr, len) -> int` (LOG=0x01, DATA_INFO=0x02, SPAN_INFO=0x04, CALLBACK=0x10).

**Build & AOT:** `hull build` embeds `compute/*.wasm` files and auto-compiles them to AOT if `wamrc` is available. AOT modules are embedded alongside `.wasm` files; at runtime, AOT is preferred over interpreter.

```bash
make wamrc                         # build AOT compiler (one-time, requires cmake + LLVM)
hull build myapp                   # auto-AOT compiles compute/*.wasm during build
hull build myapp --no-aot          # skip AOT compilation
hull build myapp --target=x86_64   # cross-compile AOT for different arch
```

For cosmocc builds, both x86_64 and aarch64 AOT files are generated automatically.

**Dev mode runs the interpreter:** `hull dev` / `hull test` never load AOT from the app directory - a `.aot.<arch>` there is native code from whoever wrote the tree, so it is ignored and the `.wasm` runs in the interpreter (AOT bytes saved as a `.wasm` are refused). Lookup: VFS AOT → VFS WASM → filesystem WASM. AOT comes from `hull build`, which compiles it with its own wamrc and embeds only that, unless `--trust-prebuilt-aot` (then committed `compute/*.aot.*` and AOT-as-`.wasm` are embedded as found). A Memory64 module needs AOT, so it runs only in a built binary.

**wamrc build:** `make wamrc` builds the WAMR AOT compiler from `vendor/wamr/wamr-compiler`. Requires cmake and LLVM (`brew install llvm` on macOS, `apt install llvm` on Linux). Override LLVM path: `make wamrc WAMRC_CMAKE_FLAGS="-DLLVM_DIR=/path/to/llvm/cmake"`. Output: `build/wamrc`.

**Configuration:** Controlled by `HL_ENABLE_WASM` (default: 1). Disable with `make HL_ENABLE_WASM=0`. WAMR adds ~256 KB to the binary.

**SIMD128:** Enabled (`-DWASM_ENABLE_SIMD=1`). Compile plugins with `-msimd128` (C) or `#[target_feature(enable = "simd128")]` (Rust). AOT maps to native SSE4.1/NEON. Interpreter cannot load v128 modules (graceful error).

**Instance pooling:** Reuses WASM instances across `compute.call()` invocations (pool max 8 per module, heap ≤ 4 MB). Reduces per-call overhead from ~2.5ms to near-zero.

**Persistent instances:** `compute.instance(name, opts?)` creates a long-lived WASM instance that retains linear memory across calls. Not pooled. Exclusively owned until `close()` or GC. Supports sync (`inst:call`/`inst.call`), async (`inst.async:call`/`inst.async.call`), and buffer mode. Gas resets per call; heap/stack are immutable. Use for stateful workloads (ML weights, pre-built indexes) where per-call instantiation cost is too high. Its linear memory can grow (`memory.grow`) by at most its `heap` size, rounded up to whole 64 KiB pages, past where it starts - more returns -1 inside the guest - and that growth counts toward the live-instance budget (`"too_many_instances"`); give a module that grows its own memory a larger `heap` (audit 15 follow-up; the same cap applies to `compute.stream` and WASM `db.udf` instances). A one-shot `compute.call` is not capped this way; a zero-copy `WasmBuffer` result counts the linear memory its instance holds when the call returns.

**Memory limits:** Configurable at three tiers. Per-call opts, CLI flags (`--wasm-heap 512M`), and compile-time (`make HL_WASM_MAX_HEAP_MB=512`). Default: 2 MB heap, 1 MB I/O. Max: ~4 GB heap, 256 MB I/O (WASM32) / 16 GB I/O (Memory64).

**Memory64:** modules compiled with 64-bit memory (`(memory i64 N)`) are detected automatically; Memory64 **requires AOT** (the fast interpreter does not support it) and `wamrc` auto-detects it from the module's `(memory i64)` type (there is no `--enable-memory64` wamrc flag in the vendored WAMR); the `hull_process` ABI becomes `(i64, i64, i64, i64) -> i32`, dispatched (8 argv cells) by the module's `is_memory64` flag. Detection goes through the public WAMR accessor `wasm_runtime_memory_is_memory64` (patch 0005), so `cap/wasm.c` needs no WAMR-internal header and no WAMR compile-time config - the config-dependent `WASMMemoryInstance` layout stays inside WAMR. Detection, the `memory64_requires_aot` guard, and the 8-cell AOT dispatch/readback are shipped and CI-gated (the `memory64_aot_dispatch` must-not-skip leg runs a real `echo64` AOT via `hl_cap_wasm_load`/`call`). See [docs/memory64_dispatch_design.md](memory64_dispatch_design.md) (#318). **Mapped spans under Memory64 are also validated** ([#334](https://github.com/artalis-io/hull/issues/334), [docs/memory64_spans_design.md](memory64_spans_design.md)): a `(memory i64)` guest reads a span window placed above `UINT32_MAX` through the SPAN_INFO record's 64-bit `base`, CI-gated (`memory64_span_readback`, must-not-skip). **`hull build` of a Memory64 compute plugin is also supported** ([#336](https://github.com/artalis-io/hull/issues/336), [docs/memory64_build_design.md](memory64_build_design.md), CI-gated `tests/e2e_compute_memory64.sh` on x86_64 + aarch64): the production path AOT-compiles a `compute/*.wasm` mem64 module (wamrc auto-detects it - no `--enable-memory64` flag) and keeps the transparent `--enable-shared-heap`, which is safe even for a heap-less call. (The earlier "segfaults heap-less" worry was a 32-bit-*target*-only WAMR bug; on Hull's x86_64/aarch64 AOT targets WAMR's `aot_runtime.c:2134` sets the safe `UINT64_MAX` sentinel, confirmed by an isolation experiment - see the design record.)

**Streaming I/O:**
```lua
-- Buffer → buffer
local result = compute.stream("module", input_data, nil, { chunk_size = 65536 })

-- File → file (never fully in memory)
compute.stream("module", { file = "input.csv" }, { file = "output.json" }, { chunk_size = 65536 })

-- Buffer → callback
compute.stream("module", data, function(chunk, index, is_last) end, { chunk_size = 65536 })
```

- Input: string, WasmBuffer, MappedBuffer, or `{ file = "path" }`
- Output: nil (return buffer), `{ file = "path" }`, or callback function
- Uses persistent instance internally. State preserved between chunks
- Each chunk has its own `gas` / `timeout_ms`, and the whole stream is also charged to the calling run: 1 instruction unit per chunk plus 1 per 64 input bytes, and the run's wall-clock deadline is checked before every chunk. Over either, the stream stops and the run fails with the usual uncatchable limit error (audit 15)
- A returned buffer is capped at the VM heap (the JS heap limit, what is left of the Lua heap): past it the stream fails with `output_too_large` - stream large outputs to a file or a callback
- Modules can query chunk metadata via `host_call(0x03)`: `hull_stream_is_first()`, `hull_stream_is_last()`, `hull_stream_chunk_index()`

**Architecture:** See `docs/wamr_architecture.md` for the full design document.

### GPU Compute (wgpu-native)

Hull supports GPU compute shaders via wgpu-native v27 (Vulkan/Metal/DX12). Disabled by default. Enable with `make HL_ENABLE_GPU=1 WGPU_LIB_DIR=vendor/wgpu`.

**Manifest declaration:** Apps must declare `gpu: true` in their manifest to access the `gpu` global. Apps without a manifest get GPU access by default (backward compat).

```lua
app.manifest({ gpu = true })
```

**Lua API:**
```lua
gpu.available()                        -- boolean
gpu.devices()                          -- { {id=0, name="Apple M1"}, ... }
gpu.compile(name, wgsl, {device=N})    -- compile WGSL shader (cached, idempotent)
gpu.load(name, {device=N})             -- load + compile shaders/<name>.wgsl from disk/VFS
gpu.dispatch(name, opts)               -- run shader, return output (string)
gpu.dispatch(name, { output = false }) -- fire-and-forget (no readback, returns true)
gpu.pipeline(stages, opts)             -- multi-stage dispatch, single submission
gpu.pipeline(stages, { output = false }) -- fire-and-forget pipeline
gpu.async.compile(name, wgsl, {device=N}) -- gpu.compile, the run parks while it compiles: true / nil, err
gpu.async.load(name, {device=N})       -- gpu.load, parked the same way
gpu.async.dispatch(name, opts)         -- async dispatch (yields to event loop)
gpu.async.pipeline(stages, opts)       -- async pipeline
gpu.buffer(name, data)                 -- create/write persistent buffer (string or MappedBuffer)
gpu.buffer(name, nil)                  -- destroy buffer
gpu.buffer_read(name)                  -- read buffer back to host
gpu.buffer_copy(src, dst, opts?)       -- GPU-side buffer copy (no CPU roundtrip)
```

**JavaScript API:**
```javascript
import { gpu } from "hull:gpu";
gpu.available()                        // boolean
gpu.devices()                          // [{id, name}, ...]
gpu.compile(name, wgsl, {device: N})   // compile WGSL shader
gpu.load(name, {device: N})            // load + compile shaders/<name>.wgsl
gpu.dispatch(name, opts)               // ArrayBuffer output
gpu.dispatch(name, { output: false })  // fire-and-forget (returns true)
gpu.pipeline(stages, opts)             // multi-stage, ArrayBuffer or Array<ArrayBuffer>
gpu.pipeline(stages, { output: false })// fire-and-forget pipeline
gpu.async.compile(name, wgsl, {device: N}) // Promise<true>; rejects as gpu.compile throws
gpu.async.load(name, {device: N})      // Promise<true>
gpu.async.dispatch(name, opts)         // Promise<ArrayBuffer>
gpu.async.pipeline(stages, opts)       // Promise
gpu.buffer(name, data)                 // create/write (ArrayBuffer, MappedBuffer, or string)
gpu.buffer(name, null)                 // destroy
gpu.bufferRead(name)                   // ArrayBuffer
gpu.bufferCopy(src, dst, opts?)        // GPU-side buffer copy
```

**Shader source policy (built binaries compile only build-time shaders).**
A shader's compile time is decided by a black-box compiler (naga plus the
platform driver), so a deployed app compiles only the shaders it was built
with:

| Where the app runs | `gpu.load(name)` | `gpu.compile(name, src)` |
|---|---|---|
| Built binary (`hull build` output; serve or `app.main`) | `shaders/<name>.wgsl` embedded at build time | only when `src` is byte-identical to an embedded `shaders/*.wgsl`; otherwise refused with `dynamic_shader_refused` (Lua `nil, err`; JS throws `gpu.compile failed: dynamic_shader_refused`) |
| Built binary with `gpu.dynamic_shaders = true` (JS `gpu: { dynamicShaders: true }`) | as above | any source, compiled first in a sandboxed helper process that is killed at its deadline, then in-process; errors `shader_error`, `compile_timeout`, `shader_helper_failed` |
| Development (`hull app.lua`, `hull dev`, no embedded files) | `shaders/<name>.wgsl` on disk | any source; without the opt-in, the first inline compile logs one WARN that the built binary will refuse it |

`hull build` checks every `shaders/*.wgsl` it embeds: the 1 MiB size cap and
the WGSL pre-check always, plus a test compile when the building `hull` has a
GPU backend and the host an adapter. A shader that fails fails the build.

```lua
app.manifest({ gpu = { dynamic_shaders = true } })   -- opt in (only `true` counts)
```

Migrating an app that compiles inline source: move each shader to
`shaders/<name>.wgsl` and call `gpu.load(name)` instead of
`gpu.compile(name, SRC)`. Set `dynamic_shaders` only when the source is truly
generated at run time. Runtime source compiles first in a helper process: one
worker process per compile, with an OS sandbox, a compile deadline at which it
is killed, and a smaller stack than the server's. A source that hangs or crashes
the compiler takes down the worker, not the server. Each distinct source still
costs a helper round trip (about 50 ms to 0.3 s; the verdict is cached) during
which the call waits, so treat request-supplied WGSL as a cost to bound
(authentication, rate limits), not as something to accept freely.

**Dispatch options:**
```lua
gpu.dispatch("shader_name", {
    uniforms = packed_binary,          -- binding 0 (16-byte aligned)
    buffers = {
        { data = bytes, usage = "read" },       -- binding 1
        { name = "persistent", usage = "read" }, -- binding 2 (named buffer)
        { size = N, usage = "readwrite" },       -- binding 3 (output)
    },
    textures = {                               -- optional texture bindings
        { name = "input" },                    -- sampled (paired: texture + sampler)
        { name = "output", storage = true },   -- storage texture (single binding)
    },
    workgroups = { x = 64, y = 1, z = 1 },
    output = 3,                        -- 1-indexed buffer to read back (Lua); default 1
    output_texture = 2,                -- 1-indexed texture to read back as raw bytes (Lua);
                                       -- alone (no `output`) it replaces the buffer default
    device = -1,                       -- -1 = default device
})
```

**Pipeline (multi-stage dispatch):**
```lua
-- Single command buffer submission, single poll, single readback.
-- Named buffers are shared across stages (max declared size allocated).
local out = gpu.pipeline({
    { shader = "normalize", buffers = {{ name = "data", data = input }}, workgroups = {x=64} },
    { shader = "score",     buffers = {{ name = "data" }, { name = "results", size = N*4 }},
                            uniforms = params, workgroups = {x=64} },
    { shader = "top_k",     buffers = {{ name = "results" }}, workgroups = {x=1} },
}, {
    outputs = { { stage = 3, buffer = 1 } },  -- 1-indexed (Lua)
    device = -1,
})
-- Single output: returns string. Multiple outputs: returns table of strings.
```
```javascript
// JS: 0-indexed outputs
const out = gpu.pipeline([
    { shader: "normalize", buffers: [{ name: "data", data: buf }], workgroups: {x:64} },
    { shader: "score",     buffers: [{ name: "data" }, { name: "results", size: N*4 }],
                           uniforms: paramsBuf, workgroups: {x:64} },
    { shader: "top_k",     buffers: [{ name: "results" }], workgroups: {x:1} },
], { outputs: [{ stage: 2, buffer: 0 }] });
// Single output: ArrayBuffer. Multiple outputs: Array<ArrayBuffer>.
```

**Fire-and-forget dispatch:** Set `output = false` to skip readback. The shader executes and persistent buffers are updated in-place, but no data is returned to the host. Returns `true` on success. Works with both `gpu.dispatch()` and `gpu.pipeline()`.

```lua
-- Update embeddings in-place on GPU (no readback)
gpu.dispatch("normalize", {
    buffers = {{ name = "embeddings" }},
    workgroups = { x = 1024 },
    output = false,
})
-- Pipeline fire-and-forget: double → triple in-place
gpu.pipeline({
    { shader = "double", buffers = {{ name = "data" }}, workgroups = {x=64} },
    { shader = "triple", buffers = {{ name = "data" }}, workgroups = {x=64} },
}, { output = false })
```

**GPU-side buffer copy:** Copy between persistent GPU buffers without CPU roundtrip.

```lua
gpu.buffer_copy("source", "dest")                           -- full copy
gpu.buffer_copy("source", "dest", { size = 1024 })          -- partial
gpu.buffer_copy("source", "dest", {
    src_offset = 0, dst_offset = 512, size = 256,           -- with offsets
})
```

**GPU Textures:**
- `gpu.texture(name, img)`. Create persistent texture from HlImage.
- `gpu.texture(name, data, opts)`. Create from raw bytes with `opts.width`, `opts.height`, `opts.format`, `opts.storage`. An empty output texture is made from zeroed bytes (`string.rep("\0", w * h * 4)`, JS `new ArrayBuffer(w * h * 4)`) with `storage = true`.
- `gpu.texture(name, nil)`. Destroy persistent texture (it never creates one).
- `gpu.texture_read(name)` → HlImage. Read back texture pixels.
- Dispatch with textures:
  ```lua
  gpu.dispatch("shader", {
      textures = {
          { name = "input" },                        -- sampled (binding N, N+1)
          { name = "output", storage = true },       -- storage (binding M)
      },
      output_texture = 2,                            -- read back as raw bytes
  })
  ```
  `output_texture` (JS `outputTexture`, 0-indexed) returns the texture's raw pixel bytes (a Lua string, a JS ArrayBuffer); `gpu.texture_read(name)` returns an HlImage instead. Given alone it is the read-back; with an explicit `output` the buffer is read back and the texture is not.
- Sampled textures get paired bindings (texture view + sampler). Storage textures get single binding.
- Binding convention: uniforms → buffers → sampled textures → storage textures (all `@group(0)`).
- A named texture's `storage` flag must match how it was created (`gpu.texture(..., { storage = ... })`): a mismatch fails the dispatch / pipeline with `texture_storage_mismatch` (audit 10 - the bind group was sized from the flag and filled from the texture, writing past it).

**Shader loading from files:** `gpu.load(name)` reads `shaders/<name>.wgsl` from disk (dev mode) or VFS (built binaries) and compiles it - on `opts.device` when given, like `gpu.compile` (a shader is compiled per device; dispatch it on the device it was compiled on). Enables shader iteration without modifying app code.

```lua
-- shaders/score.wgsl on disk (dev mode) or embedded (built binary)
gpu.load("score")                     -- reads + compiles shaders/score.wgsl
-- equivalent to: gpu.compile("score", <file contents>)
```

**Shader embedding in builds:** `hull build` and `make APP_DIR=` automatically discover and embed `shaders/*.wgsl` files into the binary via the VFS, just like `templates/`, `static/`, `compute/`, and `migrations/`. `gpu.load()` checks VFS first, then falls back to disk. So shaders work identically in dev mode and built binaries.

**Directory convention:**
```
myapp/
  app.lua
  shaders/             ← WGSL compute shaders (gpu.load)
    normalize.wgsl
    score.wgsl
  compute/             ← WASM plugins (compute.call)
    echo.wasm
  templates/           ← HTML templates
  static/              ← Static assets
  migrations/          ← SQL migrations
```

**Buffer sharing in pipelines:** Named buffers are created once and reused across stages. When multiple stages reference the same buffer name with different sizes, the maximum declared size is allocated. First stage with `data` uploads initial content; subsequent stages reuse the existing buffer. Persistent buffers (created via `gpu.buffer()`) participate by name.

**Memory-mapped file input (fs.mmap → GPU):**
```lua
-- Zero-copy: disk → mmap → GPU buffer (no Lua string intermediary)
app.manifest({ gpu = true, fs = { read = {"embeddings.bin"} } })

local mapped = fs.mmap("embeddings.bin")  -- mmap'd pointer
gpu.buffer("vectors", mapped)              -- pointer → wgpuQueueWriteBuffer directly
mapped:close()

-- Also works inline in dispatch/pipeline buffers:
local out = gpu.dispatch("search", {
    buffers = {{ data = mapped, size = mapped:len() }},
    workgroups = { x = 1024 },
    output = 1,
})
```

`gpu.buffer()`, `gpu.dispatch()`, and `gpu.pipeline()` all accept `MappedBuffer` (from `fs.mmap()`) as buffer data in both Lua and JS. This avoids copying large datasets through the scripting runtime.

**Binding layout:** Uniforms at binding 0 (if present), storage buffers at binding 1..N. WGSL shader `@binding()` annotations must match this auto-layout.

**Async dispatch:** `gpu.async.dispatch()` and `gpu.async.pipeline()` submit GPU work to the thread pool and yield to the event loop (Lua coroutine / JS Promise). Other requests are served while the GPU is working. Deep-copies all buffer data for thread safety.

**Async compile:** `gpu.async.compile(name, wgsl, opts?)` / `gpu.async.load(name, opts?)` are `gpu.compile` / `gpu.load` without the event loop waiting for the shader compiler. Everything before the compile is the synchronous call's - the same charge, shader source policy, WGSL pre-checks and (for runtime source a built binary opted into) the compile helper's verdict, with the same results - then the compile runs on its own thread while the calling run parks (Lua: the coroutine yields and gets `true` or `nil, err`; JS: the Promise resolves `true` or rejects with `gpu.async.compile failed: <err>` / `gpu.async.load: <err>`). A shader compiled already answers at once. The compile keeps its deadline (`compile_timeout` past it, the device `gpu_busy` until the compiler finishes), and while it runs the device takes no other compile and no GPU work (`gpu_busy`) - the synchronous compile held the device for the same time. A finished compile is installed by the first GPU call after it, and a request that goes away while it compiles drops only its wait: the shader is still installed. Another `gpu.async.compile` / `gpu.async.load` of the same name while it compiles waits for that compile (one compile, both get its result) instead of `gpu_busy`. Like every async op it can only wait in a handler, a task or `app.main` (`wait_refused` at a module's top level, inside middleware or with a transaction open), and needs the thread pool. The compile-helper round trip, when there is one, still runs before the call parks.

**Sandbox:** When `manifest.gpu` is set:
- macOS: allows `iokit-open` and `com.apple.MTLCompilerService` mach-lookup
- Linux: unveils `/dev/dri` (rw) and `/proc/self` (r)

**Performance (Apple M1 Max, cosine similarity on 128-dim vectors):**

| Vectors | Native C | WASM AOT | GPU | GPU vs AOT |
|---------|----------|----------|-----|------------|
| 64 | 7 µs | 7 µs | 2,630 µs | 0.0x |
| 1K | 118 µs | 108 µs | 2,630 µs | 0.0x |
| 16K | 1,830 µs | 2,534 µs | 2,629 µs | 1.0x |
| 64K | 7,270 µs | 10,969 µs | 2,653 µs | **4.1x** |

GPU latency is constant ~2.6ms (dominated by submit+poll overhead). Crossover vs AOT at ~16K vectors. Use GPU for large parallel workloads; use WASM AOT for small sequential ones.

**GPU timeout:** Dispatches time out after 5 seconds by default (configurable via `HL_GPU_TIMEOUT_MS` at compile time); a per-call `timeout` (ms) may change it, at most 60 seconds (`HL_GPU_TIMEOUT_MAX_MS`, enforced in the cap layer for both runtimes; a non-positive value means the default). A sync wait also stops at the run's deadline (`--max-run-ms`). Returns `HL_GPU_ERR_TIMEOUT`. Prevents infinite hangs from shader bugs. Applies to `dispatch`, `pipeline`, and `buffer_copy`. A timed-out dispatch or pipeline is still running on the device: its buffers stay counted against the device's memory ceiling, and the device answers further dispatches and pipelines with `gpu_busy` until that work has finished (audit 33).

**Build:** `make fetch-wgpu` downloads and SHA-256 verifies wgpu-native. Then `make HL_ENABLE_GPU=1` auto-detects `vendor/wgpu/`. macOS links Metal + QuartzCore + CoreGraphics + Foundation; Linux links `-lvulkan`. Not compatible with Cosmopolitan builds.

### Filesystem writes (`hull/fs`: `fs.write`)

`fs.write(path, bytes [, opts])` writes `bytes` to `path` (relative to the app
directory, authorized by the manifest's `fs.write` grants), creating missing
parent directories, atomically: the bytes go to a temp file beside the target
that is flushed and renamed over it, so a reader - or the file after a crash -
sees the old contents or the new, never a mix. Lua returns `true` or
`nil, err`; JS returns `true` or throws.

```lua
local fs = require("hull.fs")
fs.write("data/report.json", body)                          -- 0644 (under the umask); a replaced file keeps its bits
fs.write("data/keys/app.key", pem, { mode = "600" })        -- exactly 0600; the new data/keys/ is 0700
fs.write("data/keys/app.key", pem, { private = true })      -- the same: private is shorthand for "600"
fs.write("data/shared.csv", csv, { mode = "0640" })         -- a leading 0 is fine; parents stay 0755
```

```javascript
import { fs } from "hull:fs";
fs.write("data/report.json", body);
fs.write("data/keys/app.key", pem, { mode: "600" });
fs.write("data/keys/app.key", pem, { private: true });
fs.write("data/shared.csv", csv, { mode: "0640" });
```

`opts` (the same two names in both runtimes):

| Option | Value | Effect |
|--------|-------|--------|
| `mode` | an octal **string** of 3 or 4 digits: `"600"`, `"640"`, `"644"`, `"0600"` | The permission bits the file ends up with, exactly: the umask does not apply, and a replaced file's bits are **replaced, not merged**. Every bit must be within **0666** - no execute, setuid, setgid or sticky bit is reachable from app code (`"755"`, `"4600"`, `"1644"` are refused), and `"000"` is refused too. A **number** is refused with a message saying to pass an octal string (a decimal `600` is the classic mistake). |
| `private` | `true` | Shorthand for `mode = "600"`. May be given with `mode = "600"`; given with any other mode the two disagree and the call is refused. |

With no mode a new file is created 0644 under the process umask and a
replaced file keeps its permission bits (never setuid / setgid), as before.
When the mode has no group or other bits (`"600"`, `"400"`, `private`), the
parent directories **this write creates** are made 0700 instead of 0755;
directories that already exist are never re-moded. Whatever the mode, the
temp file is created 0600 and gets its final bits only after the data is
written and flushed, right before the rename - the bytes are never readable by
anyone but the owner while a write is in progress. The write's cost to the
instruction budget is unchanged.

### Reading outside the app directory (absolute `fs.read` grants)

An `fs.read` grant may be an **absolute** path, for configuration another
program owns (`/etc/myservice/`, a credential file under `/var/lib/...`). Such
a grant is **read only**: `fs.read`, `fs.stat`, `fs.list` and `fs.mmap` reach
it, and the same path in `fs.write` fails the manifest (`absolute_write`). The
app names the file by the same absolute path:

```lua
app.manifest({
    modules = { "hull/fs@1" },
    fs = { read = { "/etc/myservice/infer/", "/var/lib/myservice/credentials.json",
                    "/etc/myservice/policy/*.json" } },
})
local raw = fs.read("/etc/myservice/infer/qwen.json")
```

```javascript
app.manifest({
    modules: ["hull/fs@1"],
    fs: { read: ["/etc/myservice/infer/", "/var/lib/myservice/credentials.json",
                 "/etc/myservice/policy/*.json"] },
});
const raw = fs.read("/etc/myservice/infer/qwen.json");
```

| Grant | Reaches |
|-------|---------|
| `"/etc/x/dir/"` | the directory and everything under it; a symbolic link inside it cannot lead out of it |
| `"/etc/x/file.json"` | that one file (a symbolic link there is refused); it may not exist yet, but its directory must |
| `"/etc/x/*.json"` | the matching names in that directory; a pattern only in the last component |

The grant's directory is resolved when the app starts (a link in the prefix,
such as macOS's `/etc -> /private/etc`, is followed once, there) and must
exist (`not_found` otherwise). Refused at start: `"/"` and any grant reaching
the home directory or above or anything in `~/.hull` (`too_broad`), and one
that overlaps the app directory or the state directory in either direction
(`overlaps_app_root`: their `.hull` would be reachable - read app files by
their relative names). The kernel sandbox grants read access to the real
path (Seatbelt, unveil / Landlock); below it the capability layer is the
boundary. A caller path that starts with `/` selects among absolute grants
only, matched against the grant as written, not its real path. Not on
Windows (`unsupported_on_host`). A DuckDB connection gets no access through
an absolute grant.

### File owner and the process's own ids (`fs.stat`, `app.process`)

`fs.stat(path)` returns `{ type, size, mode, mtime, uid, gid }` (Lua `nil` /
JS `null` for an absent path). `uid` and `gid` are the numeric owner and group
(`st_uid` / `st_gid`) from the same `fstatat` that reads the rest, with lstat
semantics (a symlink reports the link's owner). There is no name lookup: Hull
does not call `getpwuid` / `getgrgid`, which read `/etc/passwd` and
`/etc/group` (and may consult NSS) outside the sandbox's grants. An app that
needs a name resolves it once itself, or takes the id from its configuration.

`app.process()` (on the `app` intrinsic, no declaration needed) returns the
process's own ids, read at each call: `{ uid, euid, gid, egid, groups }`,
`groups` being the supplementary groups `getgroups` reports. The field names
are the same in both runtimes.

```lua
-- Refuse to start unless the credential store is root:<the service group> 0640.
local st = assert(fs.stat("etc/credentials.json"))
local me = app.process()
local in_group = st.gid == me.egid
for _, g in ipairs(me.groups) do if g == st.gid then in_group = true end end
if st.uid ~= 0 or st.mode ~= tonumber("640", 8) or not in_group then
    error("etc/credentials.json must be root-owned, group-readable by this service, mode 0640")
end
```

```javascript
import { app } from "hull:app";
import { fs } from "hull:fs";
const st = fs.stat("etc/credentials.json");
const me = app.process();
const inGroup = st !== null && (st.gid === me.egid || me.groups.includes(st.gid));
if (!st || st.uid !== 0 || st.mode !== 0o640 || !inGroup)
    throw new Error("etc/credentials.json must be root-owned, group-readable, mode 0640");
```

On Windows (a cosmo APE) these numbers are whatever the Cosmopolitan libc
reports: synthesized from the Windows account rather than POSIX ids, and the
supplementary group list may be empty. Treat owner checks as POSIX-only.

### The running binary's identity (`app.binary`)

`app.binary()` returns `{ sha256, version }`:

| Field | Value |
|-------|-------|
| `sha256` | The SHA-256 (64 lowercase hex characters) of the executable file this process runs from - for a **built** binary only. An app run from source (`hull app.lua`, `hull dev`, `hull test`) has no binary of its own: Lua `nil`, JS `null` (never `hull`'s own hash). |
| `version` | The Hull version the binary was built from (`HL_VERSION`, as `hull version` prints it). |

Comparing `sha256` with the SHA-256 of the installed file (`sha256sum`, or
`crypto.sha256` of the file read through `fs.read`, hex-encoded) tells a
long-running process that a newer build was installed under it:

```lua
local installed = encoding.hex.encode(crypto.sha256(assert(fs.read("bin/gateway"))))
if installed ~= app.binary().sha256 then log.warn("stale code: restart me") end
```

How it is computed. A built binary opens its own executable once at startup,
before the sandbox applies (one `open(2)`, nothing read): on Linux
`/proc/self/exe` itself, on macOS the path `_NSGetExecutablePath` reports, on a
cosmo APE `GetProgramExecutableName()`. The file is hashed the FIRST time the
app calls `app.binary()`, by streaming that descriptor, and the digest is cached
for the life of the process; the descriptor is closed after. Reading an open
descriptor needs no sandbox grant, so the executable is never named in the
sandbox, and an app that never asks pays one `open`. Because the descriptor is
the file the process started from, a new build installed by `rename(2)` (the
usual way, and what `hull update` does) does not change the answer. The first
call reads the whole file on the calling thread: it is charged to the run's
budget at 1 unit per 8 bytes before the work (~4M units for a 30 MB binary,
a few milliseconds), so call it once at startup (in `app.main`) when the binary
is large. If the executable could not be opened at startup, `sha256` is absent
(and the runner logs one WARN).

This is **not** `package.sig`'s `binary_hash`, though the two often agree.
`binary_hash` is a CLAIM made at build time: `hull build --sign` hashes the
linked output and records the digest in `package.sig`, a separate file written
beside the app (the binary itself is not changed by signing). `sha256` is a
MEASUREMENT made at run time of the file the process actually runs. They
differ whenever the deployed file is not byte-for-byte the one that was built
(stripped, re-signed by `codesign`, patched), and `app.binary()` never reads
`package.sig`. Use `binary_hash` (through `hull verify --binary`) to check a
file against its signed build; use `sha256` to ask what is running now.

### Unified Buffer Protocol

All compute and GPU functions accept any buffer type as input via the unified buffer protocol (`HlBufferView` in `include/hull/buffer.h`):

| Type | Source | Lua | JS |
|------|--------|-----|-----|
| String | Literals, `string.pack` | Default | N/A |
| ArrayBuffer | JS typed arrays | N/A | Default |
| MappedBuffer | `fs.mmap(path)` | Userdata | Object |
| WasmBuffer | `compute.call(name, input, { buffer = true })` | Userdata | Object |

All four types are accepted by `compute.call()`, `compute.segment()`, `gpu.buffer()`, `gpu.dispatch()` buffer data, and `gpu.pipeline()` buffer data. This enables zero-copy data flow:

```lua
-- Disk → GPU (zero-copy via mmap)
local mapped = fs.mmap("embeddings.bin")
gpu.buffer("vectors", mapped)
mapped:close()

-- WASM → GPU (zero-copy via WasmBuffer)
local processed = compute.call("preprocess", raw_data, { buffer = true })
gpu.buffer("features", processed)  -- WasmBuffer accepted directly
```

C helper functions:
- **Lua:** `lua_get_buffer(L, idx, &view)`. Extracts `HlBufferView` from any buffer type at stack index
- **JS:** `js_get_buffer(ctx, val, &view, &str, &needs_free)`. Same for JS values

### Compute API Harmonization

WASM and GPU compute share symmetric naming where the concepts align:

| Concept | WASM (`compute.*`) | GPU (`gpu.*`) |
|---------|-------------------|---------------|
| Availability | `compute.available()` | `gpu.available()` |
| Load from file | `compute.load(name)` | `gpu.load(name)` |
| Execute | `compute.call(name, input)` | `gpu.dispatch(name, opts)` |
| Async execute | `compute.async.call(...)` | `gpu.async.dispatch(...)` |
| Persistent state | `compute.instance(name)` | `gpu.buffer(name, data)` |
| Shared data | `compute.segment(mod, seg, data)` | `gpu.buffer(name, data)` |
| Input types | string, WasmBuffer, MappedBuffer | string, WasmBuffer, MappedBuffer |
| Execution limits | Gas metering (per-instruction) | Timeout (5s wall clock) |

Intentionally different: `call` vs `dispatch` (function call vs hardware dispatch), `instance` vs `buffer` (retained linear memory vs GPU storage), `segment` vs `buffer` (read-only shared heap vs read/write GPU buffer).

### Declared commands (`hull/exec`)

An app may run a system tool only as a **declared command shape**: the binary, its fixed
arguments, and the few slots the app fills, each with a shape its value must match
([docs/design/exec_broker.md](design/exec_broker.md)). There is no shell anywhere; the
arguments reach the program exactly as matched.

> **Where it runs.** Native Linux and macOS, through the command broker (below). On both, each
> command gets exactly its own grants (on macOS each command has a broker of its own once an
> app declares two or more, since macOS refuses a second sandbox in a sandboxed process). On
> macOS a command broker killed with `SIGKILL` leaves its running calls until they exit (no
> parent-death signal; they cannot fork); the broker logs that at start as an `exec: limit:`
> line. A command cannot be
> this hull binary itself on macOS. On a host with no broker (OpenBSD, FreeBSD, a cosmo APE) an
> app with an `exec` section is refused at start, unless `--allow-degraded-sandbox` (then
> `exec.run` fails). Windows is refused at start always: its processes re-split their one
> command line, so a matched value could become several arguments.
>
> **How a command runs.** A small broker process (this binary in a hidden mode) is spawned
> before the sandbox, given the policy once, and then runs each call: it matches the arguments
> again, re-checks the binary (root-owned path, no setuid / setgid or file capabilities; a binary
> replaced since start fails with "restart the app (ESTALE)"), and starts the child with its own
> Landlock domain (execute only its binary and loader, read only `/usr /lib /lib64 /etc /proc
> /sys /dev` plus its `host.read` and `manifest.fs.read`, write only `/dev/null` plus its
> `host.write` and `manifest.fs.write`) and a seccomp filter that refuses creating processes
> (threads work), changing credentials, and any socket but `AF_UNIX` with `host.unix_sockets`. The child is killed (SIGKILL to its group) at `timeout_ms`, and
> it dies with the broker, which dies with the app, even on SIGKILL. Below Landlock ABI 6 the
> app is refused at start unless `--allow-degraded-sandbox`, which logs each missing guarantee.

```lua
app.manifest({
  modules = { "hull/exec@1" },
  exec = {
    ["unit-state"] = {
      path = "/usr/bin/systemctl",
      argv = { "show", "--no-pager", "-p", "ActiveState,NRestarts", "--",
               { prefix = "hs-", suffix = ".service", chars = "a-z0-9-", max = 64,
                 ["repeat"] = { min = 1, max = 32 } } },
      host = { unix_sockets = true },   -- systemctl connects to systemd over a pathname socket
      timeout_ms = 5000, stdout_max = 262144,
    },
    ["gpu-query"] = {
      path = "/usr/bin/nvidia-smi",
      sha256 = "<64 hex>",                         -- the pin: on the entry
      argv = { "--query-gpu=index,name", "--format=csv,noheader" },
      host = { read = { "/dev/nvidiactl" }, write = { "/dev/nvidiactl", "/dev/nvidia0" } },
      manifest = { fs = { read = { "data/gpu-ids" } } },   -- the app's own fs syntax
    },
  },
})
local exec = require("hull.exec")
local r = exec.run("unit-state", { "hs-api.service" })
-- r = { status, signal, stdout, stderr, timed_out, stdout_truncated,
--       stderr_truncated, duration_ms }
-- a command declared with stdin_max takes bytes on its stdin:
local r = exec.run("key-import", {}, { stdin = record })
```

JS: `import { exec } from "hull:exec"`; `await exec.run(name, args, { stdin })` resolves to `{ status,
signal, stdout, stderr, stdoutBytes, timedOut, stdoutTruncated, stderrTruncated, durationMs }`
(`stdout` / `stderr` are byte strings, one code unit per byte); the manifest keys are
`timeoutMs`, `stdoutMax`, `stderrMax`, `stdinMax`, `host.unixSockets`, `allowDash`
(snake_case is read too). A JS `stdin` is a string (sent as UTF-8) or an ArrayBuffer / typed array.

**A command:** `path` (absolute, no `.` / `..` / empty component), `argv` (fixed strings and
slots, at most 64, 16 KiB of fixed text), `timeout_ms` (100..60000, default 5000),
`stdout_max` (up to 16 MiB, default 64 KiB), `stderr_max` (up to 1 MiB, default 16 KiB),
`concurrency` (1..8, default 2), `env` (literal values only; `LD_*`, `DYLD_*`, `PATH`, `IFS`,
`ENV`, `BASH_ENV` refused), `host` (the grants an app manifest has no field for: `read` /
`write` absolute paths, `write` only under `/dev`, `/run`, `/tmp`, device ioctls included;
`unix_sockets`, default false), `manifest` (the command's own manifest, below), `stdin_max` (the
bytes a call may write to the command's stdin, 1..1 MiB; without it the command reads
`/dev/null`), `sha256` (optional,
64 hex characters: the digest of the main executable). At most 32 commands, each named
`[a-z0-9][a-z0-9-]{0,63}`.

**`manifest`: the command's own manifest.** A strict subset of the app manifest, with the
same field names, nesting and meaning. Today it takes `fs` only: `read` / `write` paths under
the app directory, or under `"@state/"`, written exactly as the app writes its own grants and
checked by the same parser (no absolute path, no `..`, not `.hull`). Every other app field is
refused naming the command and field (`exec.report.manifest.hosts: an app capability a
command cannot be given`), and so is a command-entry field put inside it
(`exec.report.manifest.sha256: ... it belongs on the command entry (exec.report.sha256)`).
`path`, the `sha256` pin, `argv`, `host` and the call limits stay on the entry. Three things
valid for an app are refused for a command, because a command has no capability layer to
narrow its kernel grant the way an app's is narrowed in process:

- `.` or `@state` (the whole directory): the grant would include its `.hull`;
- a pattern (`logs/*.log`): the kernel grants files and directories, not patterns;
- a path that does not exist when the app starts (`data/` with a trailing slash is a
  directory, created if absent): the broker grants the exact file or directory each entry
  names, resolved without following a symbolic link, and a write grant gives write and create,
  not read (as for the app).

A command's grant is its own, not a share of the app's: it need not lie inside the app's `fs`
grants (both are declared in the same signed manifest). Also refused at start: a relative
grant in a tool run from `/` or the home (use `@state/` there), a grant that reaches either
root's `.hull` or holds the other root, and a write grant to the app's database or its
sidecars (the default, `databases.named` and the internal database, even before their
directory exists; not a `db.open` file; at most 16 such files when a command can write). A
grant covers the object it named at start on Linux (that inode); on macOS it covers that PATH
for the app's life, so whatever is renamed into it later is covered, and a hard link at
another pathname is not reachable through it. A write grant
never deletes or renames.

What a child grant means also depends on the platform: on Linux each command gets exactly its
own grants, and so on macOS, where each command runs under a broker of its own (a macOS
command also reads the metadata of every path). Every command also reads the system trees
(`/usr /lib /lib64 /etc /proc /sys /dev` on Linux).

**The v0.26.0 spelling** `fs = { read, write }` and `unix_sockets` on the entry (JS `fs`,
`unixSockets`, `unix_sockets`) is refused since 0.28.0: the app does not load, and the error
names the command and the replacement (`exec.<name>.fs: removed in 0.28.0, use
exec.<name>.host`). Write it as `host = { read, write, unix_sockets }`.

**`sha256` pins the main executable's bytes.** The broker hashes the file from the descriptor
it will exec: at start (a mismatch refuses the app) and before every call (a mismatch fails the
call with the digest it found: "restore the binary or update the pin"). So a package upgrade
that rewrites the binary in place stops the command until the pin is updated. It covers the
main executable only, not its loader or shared libraries, and it is checked on top of the
ownership and mode checks, never instead of them. Get the value with `sha256sum`. A pinned
binary over 512 MiB is refused.

**stdin is the channel for secrets and records.** Arguments show in the process listing and
are what an audit record names; `stdin` is neither, and Hull never logs it. A call's `stdin` must
fit the command's `stdin_max`, checked by the binding and again by the broker; an empty one
counts as none. The broker writes it as the command reads it, and drops the rest when the
command exits or closes its stdin first. `opts` takes no other key (a typo is refused, never
ignored). In `hull test`, a stub function gets the stdin as its third argument (Lua a string,
JS an ArrayBuffer; nil / undefined when there is none).

**A slot** is a conjunction of linear checks, no regex: `enum` (one of these values,
excluding the rest), `prefix` / `suffix` (literal), `chars` (the allowed bytes between them,
printable ASCII ranges and literals like `a-z0-9._-`; default `[A-Za-z0-9._-]`), `min` /
`max` (byte length, default 1 / 256, at most 4096), `repeat = { min, max }` (the last argv
entry only: it takes `min`..`max` values, `min` defaults to 1), `allow_dash`. Every value is
non-empty, holds no NUL, and **never starts with `-` unless the slot sets `allow_dash`**: that
closes option injection (`--host=evil`), which is also why the example puts `--` before the
slot. All values of one call together are at most 64 KiB.

**`unix_sockets = true` grants more than it names.** It lets the command connect to ANY
pathname unix socket the service account can reach under the filesystem's permissions (the
system D-Bus, `/run/systemd/private`, a database's socket, a container runtime's if the
account is in its group), not only the one the tool needs. No other socket family is ever
allowed.

**Refused at load (the app does not start):** an unknown key anywhere in the section (a typo
is never a default left in force), a value of the wrong type or out of range, `repeat` on a
non-last entry, and a `sha256` that is not 64 hex characters. `hull/exec` without an `exec`
section is refused by the resolver. The section is part of the signed manifest.

**Lint.** `hull build` and `hull check` print a WARN (never a failure) for a command whose
binary is a general-purpose program (a shell, an interpreter, `env`, `find`, `xargs`, `ssh`,
`curl`, `sudo`, `systemd-run`, `git`, `tar`, ...), whose path is outside `/usr`, `/bin`,
`/sbin` and `/opt`, or that has a slot with no `chars` or `enum`, a slot with `allow_dash`, a
slot after fixed arguments with no `--` before it, and a stream command with no time limit,
one over 60 s, or no total on an output (below).
`hull inspect` shows each command's pin and its whole authority: `host.read`, `host.write`,
`manifest.fs.read`, `manifest.fs.write` and the scope of `host.unix_sockets`.

**Errors and refusals.** An undeclared name or an argument a slot does not admit raises (Lua)
/ throws a TypeError synchronously (JS), naming the argument and the rule, before anything
runs. A call waits like `hull.sleep`, so it is refused with code `wait_refused` where a wait is
refused (inside a database transaction, in JS middleware, at the module top level, in a request
`test.get` dispatches), and with code `busy` past 8 calls in flight, the command's
`concurrency`, or 4 MiB the server has queued for the broker and not yet sent (a stream opened
and closed at once frees its call slot but its stdin stays queued until sent). The command's output is charged to the run (1 unit per 8 bytes) when it arrives.

**`--audit`.** Every `exec.run` and `exec.stream` call writes two JSON records (`cap`
`exec.run` / `exec.stream`, the same `id` in both):
- `"event": "start"`, once the broker has the call: `name`, `args` (each escaped as log
  lines are, at most 1 KiB of each, `args_cut` when one was longer) and `stdin_bytes`.
- `"event": "end"`, when it is over:
  - `outcome` is `done`, `busy`, `refused` (the broker refused it), `lost` (the broker went or
    did not answer) or `cancelled` (the app closed the stream, or the request or task waiting
    for it went);
  - for `done`: `status`, `signal` (null when it exited), `timed_out`, `duration_ms`,
    `stdout_bytes` / `stderr_bytes` and `stdout_truncated` / `stderr_truncated`;
  - otherwise: `duration_ms` and a `reason`;
  - a stream's end record also carries the `stdin_bytes` the app wrote.

Output and stdin bytes are never logged. A call refused before it reaches the broker (an
argument a slot does not admit, `busy` in the binding, a refused wait) writes nothing, and nor
does a `hull test` stub.

**Tests.** `test.exec_stub(name, result)` (JS `test.execStub`) answers `exec.run(name, ...)`
in that test file: a result table (omitted fields default: status 0, empty output) or a
function `(args, name) -> result` that gets a copy of the arguments; `nil` / `null` removes
it. The call is matched in full before the stub answers, and the output is cut to the
command's `stdout_max` / `stderr_max`, so a test sees what the broker will return. JS stub
output is a byte string (code units 0..255) or an ArrayBuffer. Stubs reset between test
files. With no stub the call fails naming the command.

#### Streamed commands (`exec.stream`)

A command declared with `stream = true` may also be run as a **stream**: a live handle to the
running command, whose output is read as it comes and whose stdin can be written while it runs
(a log follower, a progress bar, a long job, a line-oriented helper). Design:
[docs/design/exec_stream.md](design/exec_stream.md).

```lua
app.manifest({
  modules = { "hull/exec@1" },
  exec = {
    follow = { path = "/usr/bin/journalctl", argv = { "-f", "-u", "hs-api.service" },
               stream = true, timeout_ms = 0,              -- no time limit
               idle_ms = 300000,                           -- but ended after 5 min of silence
               stdout_max = 1073741824, stderr_max = 65536 },
    helper = { path = "/usr/local/libexec/hs-helper", stream = true,
               timeout_ms = 600000, stdout_max = 16777216, stderr_max = 65536,
               stdin_max = 16777216 },                     -- the total over the stream's life
  },
})
local exec = require("hull.exec")
local s = exec.stream("follow")              -- at once; the command starts
while true do
  local c = s:read()                          -- waits; { fd = "stdout" | "stderr", data } or nil
  if not c then break end
  -- ...
end
local r = s:result()   -- { status, signal, timed_out, idle_timed_out, stdout_truncated,
                       --   stderr_truncated, stdout_length, stderr_length, duration_ms }

local h <close> = exec.stream("helper", {}, { stdin_open = true })
h:write("ping\n")                           -- waits only for the broker's credit
local reply = h:read()
h:close_write()                               -- EOF on its stdin
```

JS: `exec.stream(name, args?, { stdin, stdinOpen })` returns the stream at once; `read()`
resolves to `{ fd, data: Uint8Array }` or `null` once both pipes are closed, `for await (const c
of s)` reads every chunk (breaking out closes the stream), `write(bytes)` resolves once the
broker has them, `closeWrite()`, `close()`, and `result()` resolves to `{ status, signal,
timedOut, idleTimedOut, stdoutTruncated, stderrTruncated, stdoutLength, stderrLength,
durationMs }`.

**The declaration.** `stream = true` keeps every rule of a command (path, argv slots, `host`,
`manifest`, `sha256`, `concurrency`) and changes three limits:

| Field | `exec.run` command | `stream = true` command |
|---|---|---|
| `timeout_ms` | 100..60000 (default 5000) | `0` (no time limit) or 100..2^32-2 (default 5000) |
| `stdout_max` / `stderr_max` | up to 16 MiB / 1 MiB, buffered | any total (Lua up to 2^63, JS 2^53 - 1), or omitted for none; never buffered whole |
| `stdin_max` | up to 1 MiB, one buffer | any total the app may write over the stream's life |
| `idle_ms` (JS `idleMs`) | refused | `0` / omitted (none) or 100..2^32-2: end the stream once the command has written nothing for this long |

The time a command waits because the app is not reading COUNTS toward its timeout: a reader
that stops makes it time out, never keeps it alive. With `timeout_ms = 0` the command runs
until it exits, the app closes the stream, its request goes, the stream is collected, or Hull
stops - or, with `idle_ms`, once it has written nothing to stdout or stderr for that long: the
broker kills it and the result has `timed_out` and `idle_timed_out` set. Unlike `timeout_ms`,
the idle clock stands still while a pipe waits on the app (its 256 KiB window is full): a slow
reader never makes a busy command look idle, and the clock starts again when the app reads.
Waiting for stdin does not stop it: a command blocked reading input the app has not sent yet is
silent, and is ended at its `idle_ms` like any other - keep `idle_ms` above the longest gap
between the app's writes, or close stdin (`close_write`) once the input is done. So
`idle_ms` is the bound for a long-lived stream whose reader has no client behind it - a timer, a
task, `app.main` - where nothing else would end a command that has hung. A command BROKER that
hangs (alive, not answering) is found by Hull's heartbeat whatever the command declares: after
15 s of silence while calls are in flight and 45 s more with no answer, every call on it fails
(`exec: the command broker stopped answering`; a stream's reads end and `result()` raises it)
and `exec.*` is refused until the app restarts. A stream command still answers `exec.run`, with `exec.run`'s limits (at most 60 s, 16 MiB,
1 MiB; a command with no time limit runs 60 s under `exec.run`) and `exec.run`'s semantics: its
output is cut at the cap and the command runs on, where a stream is KILLED at its total
(`stdout_truncated = true`, `signal = "SIGKILL"`). `exec.stream` of a command without
`stream = true` is refused: the broker checks that too, so a compromised app process cannot
read an ordinary command's output as it comes.

**Back pressure, not buffering.** The broker reads each pipe only while the app has room: at
most 256 KiB per pipe is in flight, in chunks of at most 64 KiB. A chunk goes to the app at once
when the app has caught up, and is coalesced for up to 20 ms only while it lags, so a request /
reply exchange over stdin and stdout is not delayed. `write` sends what the broker's credit
allows and waits for the rest (at most 1 MiB per call); a write while another is waiting is
refused `busy`, as is a second read while one waits. The output is charged to the run as it is
read (320 units a chunk + 1 per 8 bytes).

**Off-heap bytes count against the heap limit.** Output queued for the app, and a write's copy
waiting for credit, sit outside the VM heap. They count on the VM's off-heap total with its
owned buffers and async copies, under the heap limit (`-m`). Each is given back when the app
reads the chunk or the write is sent. Past the limit a write is refused `busy`, and a chunk
that arrives ends its stream: `read()` returns what was queued, then nil, and `result()`
raises the reason. With 8 streams the windows add up to at most 4 MiB, so this matters only
when other off-heap copies fill most of the limit.

**It ends with its owner.** `close()` (and Lua `<close>` / `__gc`, a JS stream collected) kills
the command; so does a client disconnect or a cancelled run while a read waits, the broker's
loss (every stream fails, a parked write as `stdin_closed`) and Hull's shutdown. After `close()`
reads return nil / null and `result()` reports `SIGKILL` (unless the command had ended).

**Errors and refusals.** As for `exec.run`, an undeclared name or a bad argument raises at
once. A read, write or result that would wait is refused `wait_refused` where a wait is refused
(in a database transaction, in JS middleware, at the module top level); `exec.stream` itself
is refused there too, and `busy` past 8 calls in flight, the command's `concurrency` or 4 MiB
queued for the broker. A write
that would wait is refused BEFORE anything is sent. A write past `stdin_max` fails with
`stdin_too_large`, a write after `close_write` or once the command closed its stdin with
`stdin_closed`.

**Tests.** `test.exec_stub(name, result)` answers `exec.stream` too: the result carries `chunks
= { { fd = "stdout" | "stderr", data = ... }, ... }`, read in order, one per read, then the
result fields (`status`, `signal`, `timed_out`, `duration_ms`), and an optional `on_write(bytes)`
(JS `onWrite`) that returns more chunks for each write. A stub function `(args, name, stdin)`
may return the same. The chunks are cut at the command's totals and the stream is then
"killed", as the broker does, and nothing waits, so a stream stub works inside a request
`test.get` dispatches. Stream stubs need a host with the command broker (Linux, macOS).

**Lint and inspect.** `hull build` / `hull check` also WARN about a stream command with no time
limit, one over 60 s, and one with no total on stdout or stderr. `hull inspect` shows a stream
command's own limits (an unbounded one flagged `[!]`) and the `exec.run` limits derived from
them, and the startup report marks each stream command and its time limit.

### Test harness (`hull test`)

`hull test` loads the app once and runs every `test_*.lua` / `test_*.js`
under it; `test` is a global in those files.

| Lua | JS | |
|---|---|---|
| `test(name, fn)` | `test(name, [opts,] fn)` | register a case (JS: `fn` may be async; `opts.timeout` ms) |
| `test.get/post/put/delete/patch(path, opts?)` | same | in-process request through the app's routes and middleware: `{ status, body, json?, headers }` |
| `test.run_main(args, opts?)` | `test.runMain(args, opts?)` | run `app.main` once: `{ code, stdout, stderr }` |
| `test.run_transform(spec)` | `test.runTransform(spec)` (a Promise) | a build plugin: run its `app.transform` once against a stub host: `{ outputs, diagnostics, error? }` ([design](buildcontext_design.md) §13.6) |
| `test.eq(a, b, msg?)`, `test.ok(v, msg?)`, `test.err(fn, pattern?)` | same | assertions |

`test.eq` is strict equality - Lua raw equality (no `__eq`), JS `===`: values
of different types are never equal (`0` is not `null` or `false`, `null` is not
`undefined`), numbers, strings and booleans compare by value, and tables /
objects by identity, never deeply: two separate tables or objects with the same
contents are not equal. Compare fields one at a time.

`test.run_main` / `runMain` (for an app that registers `app.main`, with or
without routes): `args` becomes `ctx.args` (strings); `ctx.stdout` /
`ctx.stderr` are captured into the result, the process's own streams
untouched. `opts.stdin` (Lua a string, JS a string or bytes) is what
`ctx.stdin` reads; `opts.env` is exactly `ctx.env`, and each name must be in
the manifest's `env` list (else the call raises); `opts.timeout_ms` /
`timeoutMs` bounds main's waits (default 10 s, never past the case's
deadline; a main still waiting is abandoned and the call raises). An error
or rejected promise in main is `code = 1` with `[hull:main] error: ...` on
the captured stderr. JS also returns `stdoutBytes` / `stderrBytes`, the
captured bytes as written (`stdout` / `stderr` decode them as UTF-8). main's
waits (`hull.sleep`, `http.fetch`, `db.async`,
`compute.async`) are driven on the test run's event loop. main runs on the
case's instruction budget, as a `test.get` request does, and inside the
case's transaction if it has one open (main cannot wait then). Each call is
a fresh invocation of the loaded app; no signal reaches it.

## Terminal UI API surface

Design: [tui_mode.md](tui_mode.md). Contributor notes stay in `CLAUDE.md` ("Terminal UI module").


```lua
local tui = require("hull.tui")

-- Canonical entry point.
tui.run({
    draw     = function(t) ... end,        -- required, called every tick + on event
    on_event = function(ev) return nil end,-- nil = keep going; non-nil = exit token
    tick_ms  = -1,                         -- -1 = block until event; 100 = 10Hz
    mouse    = false,                      -- opt-in SGR mouse (CSI <btn>;<x>;<y> M)
    paste    = false,                      -- opt-in bracketed paste
    focus    = false,                      -- opt-in focus in/out events
    kitty_kbd= false,                      -- opt-in Kitty keyboard protocol
})

-- Helpers.
tui.list(items, opts?)        -- scrollable picker; returns picked index or nil
tui.confirm(msg)              -- y/N prompt; returns boolean
tui.input(prompt, opts?)      -- single-line editor with cursor + editing keys
tui.frame(opts, fn)           -- bordered area; opts.border ∈ single/double/round/ascii
tui.progress(pct, opts?)      -- "[████░░] 67%"
tui.spinner(state)            -- ⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏. Returns frame + next state
tui.theme()                   -- "dark" | "light" | "unknown" (cached at acquire)
tui.caps()                    -- { truecolor, color256, color, mouse, focus, kitty_kbd, clipboard }
tui.clipboard_set(text)       -- OSC 52 write to system clipboard
tui.async(fn)                 -- spawn a detached coroutine on the event loop

-- Escape-hatch primitives (use tui.run instead).
tui.enter() / tui.leave()
tui.size() / tui.theme() / tui.caps()
tui.clear() / tui.invalidate() / tui.move(x, y) / tui.style(opts)
tui.print(x, y, s) / tui.write(s) / tui.flush()
tui.poll(timeout_ms)          -- yields to event loop; returns event or nil
```

JS API is the same shape (`import { tui } from "hull:tui"`) in camelCase: `tui.enableMouse`, `tui.clipboardSet`, `tui.run({ onEvent, tickMs, kittyKbd })`, and `tui.caps()` names the Kitty flag `kittyKbd`. JS `tui.poll(timeoutMs)` returns an event that is already queued synchronously (an event object, not a Promise); otherwise `tui.poll(0)` (or no argument) returns `null` synchronously, and any other timeout returns a `Promise<event|null>` (a negative timeout waits for an event with no time limit).
