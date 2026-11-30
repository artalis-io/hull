# Fuzzing

libFuzzer + ASan/UBSan harnesses for Hull's own untrusted-input parsers.
Modelled on `vendor/keel/fuzz` (Keel fuzzes the HTTP / multipart / WebSocket
/ response parsers in its own tree; these cover the parsers that live in
Hull's source, so the two trees don't overlap).

## Harnesses

| Harness | Target | Why |
|---|---|---|
| `fuzz_sh_json` | `sh_json_parse` + accessors + the `a.b[2].c` path-expression parser | Parses untrusted request bodies and config; the recursive walk exercises traversal, not just parsing. |
| `fuzz_path_normalize` | `hl_path_normalize` | Canonicalises `require()`/`import()` paths in place - a `..`-escape or OOB write is a sandbox-traversal primitive. The harness asserts the escape-prevention post-condition. |
| `fuzz_mime_sniff` | `hl_cap_mime_sniff` | Magic-byte + shape sniffing run on the first ~4 KiB of untrusted stored upload bytes; an over-read past `len` while matching a prefix or validating UTF-8 is a crash / info-leak. ASan brackets an exact-sized buffer. |
| `fuzz_encoding` | `hl_hex_decode` / `hl_base64_decode` (every flag set) + the encoders | Strict decoding of untrusted text (SCRAM, DSN escapes, signatures, anything an app decodes through `hull.encoding`). Asserts more than no-crash: accepted text must re-encode to exactly itself (one encoding per value), and any bytes must round-trip. |
| `fuzz_ssh` | every `hull.ssh` parser (packet framing, identification, KEXINIT + negotiation, ECDH reply, host key and signature blobs, SFTP, userauth, channel messages, known_hosts, private key files, the terminal sanitizers) and a whole scripted connection: handshake, auth, `exec`, a mid-session rekey, SFTP | Everything an SSH server sends is parsed by this pure-Lua stack, most of it before authentication. Lua turns a bounds mistake into an error rather than heap corruption, but an error that is not an `ssh...:` refusal or a coded reason is still a crash to the caller. The oracle rejects any other error and checks returned values (lengths enforced, names printable, sanitized text free of controls). An instruction budget turns an unbounded loop into a finding. Targets and oracle: `ssh_driver.lua`; seeds: `gen_ssh_corpus.lua`. |
| `fuzz_log_escape` | `hl_log_escape_line` (both log callbacks) | App text reaching a log call must not forge a record (audit 27). Oracles: exact-size buffers at every size, no raw CR / LF, output is the longest whole-token prefix of the reference escaping. |
| `fuzz_http_guard` | `hl_http_url_redact`, `hl_http_reserved_header`, `hl_http_method_valid`, `hl_http_header_redirect_safe` | The audit-log URL form must drop userinfo / query / fragment (audit 17), and the header / method guards decide what reaches Keel's request writer and what follows a cross-origin redirect (audits 22 / 23 / 26). Oracles: the password marker never survives redaction, a Keel-valid URL redacts to exactly its part before `?` / `#` (real `kl_url_parse`), and each predicate agrees with an independent reference. Keel's client entry points are stubbed in `fuzz_http_guard_stubs.c`. |
| `fuzz_sql_kw` | `hl_sql_txn_kind_ex` (both comment rules), `hl_cap_db_sql_calls_dynamic_sql`, `hl_cap_db_check_namespace`, `hl_db_session_sql_refused` | A COMMIT / ROLLBACK the backends answer unsent must be the whole text (audit 12); DuckDB's dynamic-SQL refusal must see every call (audit 25); a session-altering statement appended after a newline is refused whatever precedes it (audit convergence phase 3). Metamorphic oracles over raw text, plus a construct mode whose meaning under the Postgres lexer is known by construction. |
| `fuzz_dsn_redact` | `hl_db_dsn_redact` | The DSN form `hull migrate` prints must never hold the password (audits 9 / 10). Oracles: password marker never survives, bounds and truncation at every size. |
| `fuzz_mysql_stmt` | `my_sql_single_statement`, `sql_is_rollback`, `my_sql_txn_kind` (static, the backend TU is included) | Under `CLIENT_MULTI_STATEMENTS` a text called one statement must be one (audits 10 / 12). Construct mode knows the statement count under MySQL's lexer. The wire client is stubbed in `fuzz_mysql_stmt_stubs.c`. |
| `fuzz_mysqlwire` | `hl_my_frame_next` + the cursor, the OK / ERR / Handshake v10 / ColumnDefinition41 / COM_STMT_PREPARE_OK parsers, the version readers (`hl_my_bin_collation`, `hl_my_roles_supported`) and `hl_my_role_restore_sql` | Every MySQL packet is server (or on-path) bytes. The version string picks the `_hull_*` collation, and an accepted CURRENT_ROLE() list becomes a `SET ROLE` the reset sends: the oracle refuses one that holds a `;` outside backticks or overruns its buffer (audit 44). |
| `fuzz_pg_msg` | the Postgres connection layer's handlers (`cap/pg_conn.c`): the startup exchange (SCRAM server-first / final, cleartext, ParameterStatus, BackendKeyData, the ErrorResponse / Notice field loops), a query's reply (RowDescription, DataRow, CommandComplete's affected count, Copy, NotificationResponse) and a simple script | Above the frame reader `fuzz_pgwire` covers: what the handlers do with the frames (audit 44). The real code runs over a fake transport (`fuzz_db_wire_stubs.c`) that serves the input in chunks whose size it chooses; the crypto, budget and TLS client are stand-ins, so neither Keel nor mbedTLS is linked. |
| `fuzz_mysql_rows` | the MySQL connection layer's handlers (`cap/mysql_conn.c`): the greeting and auth exchange (AuthSwitchRequest, caching_sha2 AuthMoreData), the post-auth VERSION() / login reads, a text reply (lenenc cells, MORE_RESULTS chains), a prepared statement's binary rows (NULL bitmap, every type's decoder, temporal formatting) and a multi-statement script | Above the packet reader `fuzz_mysqlwire` covers (audit 44). Same fake transport as `fuzz_pg_msg`. |
| `fuzz_wasm_log_escape` | `hl_cap_wasm_log_escape` (cap/wasm_log.c) | A guest's `HL_WASM_OP_LOG` text must not write a log line of its own (audit 26). Oracles: exact-size buffers at every size, no raw control byte, a message that fits copied whole, else the longest whole-token prefix + `...`. Found an escape split by the `...` (`a\x0...`). |
| `fuzz_plain_value` | `hl_pv_check` + the reader (shared/plain_value.c) | The build plugin channel's value encoding: the bytes a plugin process sends its host (docs/buildcontext_design.md §9.1). Oracles: no read outside the buffer, an accepted value is canonical (walked and re-written byte for byte), and a truncated one is refused. |
| `fuzz_exec_policy` | `hl_exec_policy_validate` + the readers (cap/exec.c) | The encoded `exec` manifest section, which the command broker (PR 2) reads from the app process it no longer trusts. Oracles: no read outside the buffer, and every reader stays inside a policy the validator accepted. |
| `fuzz_exec_slot` | `hl_exec_slot_match` via `hl_exec_check_call`, and the builder's `chars` parser | Every `exec.run` argument reaches the matcher. Oracles: no read outside a value, and an admitted value is never empty, never holds a NUL, and never starts with `-` unless the slot allows a dash. |
| `fuzz_exec_frames` | the command broker's handling of the frames the server sends (RUN / KILL / CREDIT / STDIN), driving a real broker process (`HULL_FUZZ_HULL`, an ASan build finds more) | A compromised app process can write any frame payload. Oracles: the broker never exits or stops answering, a stream never sends past its 256 KiB window, no frame reaches an id after its final frame, and a plain call still completes after every input. Not in `make fuzz`: run by the Linux exec-broker CI job and `make fuzz-exec-frames`. |
| `fuzz_unix_match` | `hl_unix_pattern_match`, `hl_unix_entry_valid`, `hl_unix_entry_resolve` (shared/unix_path.c) | Decides which manifest `net.unix_socket.paths` entry admits the socket an app names for `unixSocket.exchange`, a `*` standing for one component. Oracles: an independent reference matcher agrees, a match never puts an empty, `.`, `..` or dot-leading component in a `*` position, and a resolved wildcard entry's check prefix ends right before its first `*`. |
| `fuzz_migrate_name` | `hl_migrate_embedded_name` | Only top-level `migrations/<name>.sql` may run in a built binary (audits 25 / 27). Oracle: an independent reference. The rest of `migrate.c` is stubbed in `fuzz_migrate_name_stubs.c`. |

## Build & run

libFuzzer needs a clang that ships the fuzzer runtime.

```sh
# Linux
make fuzz CC=clang

# macOS (Apple clang lacks libclang_rt.fuzzer_osx.a)
make fuzz CC=/opt/homebrew/opt/llvm@18/bin/clang

# Run a harness over its corpus (writes new finds into the corpus dir)
./fuzz/fuzz_sh_json fuzz/corpus_sh_json/ -max_total_time=60
./fuzz/fuzz_path_normalize fuzz/corpus_path_normalize/ -max_total_time=60
./fuzz/fuzz_mime_sniff fuzz/corpus_mime_sniff/ -max_total_time=60
./fuzz/fuzz_exec_policy fuzz/corpus_exec_policy/ -max_total_time=60
./fuzz/fuzz_exec_slot fuzz/corpus_exec_slot/ -max_total_time=60
HULL_FUZZ_HULL=build/hull ./fuzz/fuzz_exec_frames fuzz/corpus_exec_frames/ -max_total_time=60 -timeout=60

# Or the time-boxed pass CI runs (FUZZ_TIME overrides the per-target seconds):
make fuzz-run CC=clang FUZZ_TIME=60
```

A crashing input is written as `crash-<sha1>` (git-ignored). Reproduce with
`./fuzz/fuzz_sh_json crash-<sha1>`.

## Corpus

`corpus_<target>/` holds the curated seeds (named for what they test) plus
a **grown** set (hash-named): the inputs a 20-minute run of every target
found new coverage with, minimized against the seeds (`-merge=1`). With them
CI's 60-second runs start from that depth instead of from the seeds. Crash
artifacts are `.gitignore`d.

To grow a corpus again, fuzz into a scratch directory and merge back only
what adds coverage, so the checked-in set stays minimal:

```bash
mkdir -p /tmp/grow && ./fuzz/fuzz_<t> /tmp/grow fuzz/corpus_<t>/ -max_total_time=1200
./fuzz/fuzz_<t> -merge=1 fuzz/corpus_<t>/ /tmp/grow
```

Run `fuzz_lua_source` / `fuzz_js_source` / `fuzz_ssh` from the repo root
(they load their drivers by relative path).

`corpus_ssh/` is the exception to "curated by hand": it is generated by
`lua fuzz/gen_ssh_corpus.lua` (plain Lua 5.4, from the repo root) out of the
`hull.ssh` builders, so the seeds stay valid as the protocol code changes.
Each file's first byte selects the target in `ssh_driver.lua`. The
connection seeds complete a real handshake against the harness's stub
crypto (every signature verifies; the AEAD is the identity with a zero tag),
which is what lets the fuzzer reach userauth, channels and rekey.

## Adding a target

1. Write `fuzz/fuzz_<name>.c` with `int LLVMFuzzerTestOneInput(const uint8_t *, size_t)`.
2. Add a build rule + the target to `fuzz:` in the Makefile (compile the
   parser's sources fresh under `$(FUZZ_CFLAGS)` - these parsers are small
   and self-contained, so no `libhull_platform.a` link).
3. Add `corpus_<name>/` seeds and a CI step.

## What is intentionally *not* fuzzed here

Two parsers that look like targets aren't cleanly fuzzable at the C level,
so they're deliberately left out rather than wrapped in a misleading harness:

- **The manifest extractor** (`manifest_extract_file.c`) spins up a transient
  QuickJS runtime to evaluate `app.manifest({...})` - fuzzing it is fuzzing
  QuickJS, which QuickJS's own corpus already covers.
- **The template compiler** lives in `runtime/{lua,js}/mod_template.c`: the
  parser is implemented *in* Lua/JS, code-generated, and compiled by the
  interpreter. There is no pure-C entry point to feed bytes to.

Other candidates were assessed and skipped on value, not difficulty:
`hl_sig_read` is a thin layer of `sh_json_get` field reads over the
already-fuzzed `sh_json` parser (its hex-decode + Ed25519 path lives in the
separate `hl_sig_verify`); `hl_csp_resolve` and the size-string parser take
operator *config*, not request input, so they're outside the untrusted-input
threat model these harnesses target.
