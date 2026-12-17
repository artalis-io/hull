# Application inventory at b0b12c4db87f01082149aa926fd9119144070b87

Headings identify src/hull/module_registry.c entries and lines. Flags omit HL_MOD_CAP_. Follow dependencies recursively for inherited requirements. Flags describe resolver requirements. Data grants are separate. See [runtime contracts](assessment.md) and [profile](compatibility.md). Unpaired services remain extensions.

One fresh CLI per entry and language, only that module requested. JS uses namespace imports with slash replaced by colon, Lua uses require with dots except global app. Enumerated keys to depth four include aliases, constants and possibly internal details. A failed import says nothing about other builds. Types link signatures and returned interfaces. Source links include registration and backing units. The [symbol index](symbols.tsv) includes conditional and private implementation details. Test leads are static module references or filename matches, including indirect consumers. No match means unassigned coverage. Neither enumeration nor type presence proves behavior.

Additional surfaces include [globals](../../types/hull/globals.d.ts), [handler and CLI objects](../../types/hull/core.d.ts), [test globals](../../types/hull-test/test.d.ts) and both mod_test.c bindings. See the HTTP server for route decorators. Tool-host APIs and internal modules are excluded from the application contract.

### Conditional and non-module surfaces

The following complete the CLI export probe with source-only records. Includes build-dependent methods. See the linked declarations under each registry item for argument types.

| Source | JS | Lua |
|---|---|---|
| J/L mod_app.c, types/hull/app.d.ts | app.get, post, put, delete, del, patch, options, use, usePost, router, ws, sse, every, daily, transform | Same registration names except use_post. Router methods take the receiver. |
| J/L mod_gpu.c, gpu_funcs and async tables | gpu.available, devices, compile, load, dispatch, pipeline, buffer, bufferRead, bufferCopy, texture, textureRead | Same names with buffer_read, buffer_copy, texture_read. Both async tables expose compile, load, dispatch, pipeline. Texture read needs image support. |
| J/L mod_exec.c | exec.run, stream and handle read, write, closeWrite, close, result, async iteration | run, stream and handle read, write, close_write, close, result |
| J/L mod_unix_socket.c | unixSocket.exchange | exchange |
| J/L mod_tui.c and stdlib tui | enter, leave, size, caps, theme, clear, invalidate, move, style, print, write, flush, poll, clipboardSet, enableMouse, enablePaste, enableFocus, enableKittyKbd, run, list, confirm, spinner, progress, frame, input, async, MOD_SHIFT/ALT/CTRL/SUPER | See native registration and stdlib functions in symbols.tsv for snake_case spellings. |
| J runtime plus globals.d.ts | console.log/info/warn/error and hull.sleep/map | hull.sleep, async, gather, map in L/async.c:1886–1905. Guarded coroutine, base, table, string, math and utf8 in L/runtime.c:397–418. |

J and L stand for src/hull/runtime/js and src/hull/runtime/lua. Build plugin, server, socket and timer decorators require their respective modules. The app probe used no decorators.

Lua test-only methods in L/mod_test.c test_methods include get, post, put, delete, patch, eq, ok, err, run_main, exec_stub and run_transform. JS hull.map is installed in J/async.c:1960.

## hull/app@1 · L42

Flags 0. Dependencies none.

**js** [mod_app.c](../../src/hull/runtime/js/mod_app.c) [runtime.c](../../src/hull/runtime/js/runtime.c) [async.c](../../src/hull/runtime/js/async.c)

`app app.binary app.getManifest app.main app.manifest app.process`

**lua** [mod_app.c](../../src/hull/runtime/lua/mod_app.c) [runtime.c](../../src/hull/runtime/lua/runtime.c) [async.c](../../src/hull/runtime/lua/async.c)

`binary get_manifest main manifest process`

[Types](../../types/hull/app.d.ts) · Native candidates [self.c](../../src/hull/cap/self.c)

Test leads `tests/fixtures/generation_js/tests/test_app.js`, `tests/fixtures/generation_lua/tests/test_app.lua`, `tests/fixtures/plugin_demo/app_gen_js/tests/test_app.js`, `tests/fixtures/plugin_demo/app_gen_lua/tests/test_app.lua`, `tests/e2e_kv.sh`.

## hull/archive/tar@1 · L56

Flags 0. Dependencies none.

**js** [mod_tar.c](../../src/hull/runtime/js/mod_tar.c)

`tar tar.create tar.extract tar.pack tar.parse`

**lua** [mod_tar.c](../../src/hull/runtime/lua/mod_tar.c)

`create extract pack parse`

[Types](../../types/hull/modules/archive.tar.d.ts) · Native candidates [tar.c](../../src/hull/cap/tar.c)

Test leads `tests/hull/cap/test_tar.c`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/attachment@1 · L67

Flags 0. Dependencies blob crypto db fs mime time.

**js** [attachment.js](../../stdlib/js/hull/attachment.js)

`attachment attachment.delete attachment.init attachment.metadata attachment.read attachment.readToFile attachment.store attachment.sweep`

**lua** [attachment.lua](../../stdlib/lua/hull/attachment.lua)

`delete init metadata read read_to_file store sweep`

[Types](../../types/hull/modules/attachment.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_attachment.sh`, `stdlib/js/hull/tests/test_stdlib_audit23.js`, `stdlib/js/hull/tests/test_stdlib_audit27.js`, `stdlib/lua/hull/tests/test_stdlib_audit23.lua`, `stdlib/lua/hull/tests/test_stdlib_audit27.lua`.

## hull/blob@1 · L79

Flags FS. Dependencies none.

**js** [mod_blob.c](../../src/hull/runtime/js/mod_blob.c)

`blob blob.atime blob.cleanup blob.count blob.delete blob.exists blob.get blob.init blob.iter blob.put blob.putVerified blob.reader blob.size blob.totalSize blob.writer`

**lua** [mod_blob.c](../../src/hull/runtime/lua/mod_blob.c)

`atime cleanup count delete exists get init iter put put_verified reader size total_size writer`

[Types](../../types/hull/modules/blob.d.ts) · Native candidates [blob.c](../../src/hull/cap/blob.c) [blob_store.c](../../src/hull/shared/blob_store.c)

Test leads `tests/e2e_blob.sh`, `tests/hull/cap/test_blob.c`, `tests/e2e_attachment.sh`, `tests/e2e_test_harness.sh`, `tests/hull/runtime/js/test_js.c`.

## hull/build-plugin@1 · L88

Flags 0. Dependencies none.

**js** [mod_app.c](../../src/hull/runtime/js/mod_app.c) [build_plugin.c](../../src/hull/runtime/js/build_plugin.c)

`app.transform (plugin only) (source note, direct probe failed)`

**lua** [mod_app.c](../../src/hull/runtime/lua/mod_app.c) [build_plugin.c](../../src/hull/runtime/lua/build_plugin.c)

`app.transform (plugin only) (source note, direct probe failed)`

[Types](../../types/hull/app.d.ts) · Native candidates [build_plugin.c](../../src/hull/shared/build_plugin.c)

Test leads `tests/fixtures/generation_js/tests/test_app.js`, `tests/fixtures/generation_lua/tests/test_app.lua`, `tests/fixtures/plugin_demo/app_gen_js/tests/test_app.js`, `tests/fixtures/plugin_demo/app_gen_lua/tests/test_app.lua`, `tests/e2e_plugins.sh`.

## hull/cache@1 · L98

Flags 0. Dependencies time encoding.

**js** [cache.js](../../stdlib/js/hull/cache.js)

`cache cache.clear cache.delete cache.fetch cache.get cache.has cache.new cache.open cache.set cache.size default default.clear default.delete default.fetch default.get default.has default.new default.open default.set default.size`

**lua** [cache.lua](../../stdlib/lua/hull/cache.lua)

`DEFAULT_MAX_BYTES DEFAULT_MAX_ITEMS clear delete fetch get has new open set size`

[Types](../../types/hull/modules/cache.d.ts) · Native candidates [cache_dir.c](../../src/hull/shared/cache_dir.c) [cache_registry.c](../../src/hull/shared/cache_registry.c)

Test leads `tests/e2e_cache.sh`, `tests/e2e_cache_module.sh`, `stdlib/js/hull/tests/test_kv_cache.js`, `stdlib/lua/hull/tests/test_kv_cache.lua`, `tests/e2e_kv.sh`.

## hull/compute@1 · L103

Flags WASM. Dependencies none.

**js** [mod_compute.c](../../src/hull/runtime/js/mod_compute.c) [mod_buffer.c](../../src/hull/runtime/js/mod_buffer.c)

`compute compute.async compute.async.call compute.available compute.buffer compute.call compute.instance compute.load compute.segment compute.stream`

**lua** [mod_compute.c](../../src/hull/runtime/lua/mod_compute.c) [mod_buffer.c](../../src/hull/runtime/lua/mod_buffer.c)

`async async.call available buffer call instance load segment stream`

[Types](../../types/hull/modules/compute.d.ts) · Native candidates [wasm.c](../../src/hull/cap/wasm.c) [wasm_buffer.c](../../src/hull/cap/wasm_buffer.c) [wasm_data.c](../../src/hull/cap/wasm_data.c) [wasm_log.c](../../src/hull/cap/wasm_log.c) [wasm_spans.c](../../src/hull/cap/wasm_spans.c) [wasm_stream.c](../../src/hull/cap/wasm_stream.c) [wasm_watchdog.c](../../src/hull/cap/wasm_watchdog.c)

Test leads `tests/e2e_compute.sh`, `tests/e2e_compute_memops.sh`, `tests/e2e_compute_memory64.sh`, `tests/e2e_compute_aot_bounds.sh`, `tests/e2e_compute_async_trap.sh`.

## hull/config@1 · L113

Flags 0. Dependencies env fs encoding.

**js** [config.js](../../stdlib/js/hull/config.js)

`config config.get config.loadDotenv config.require default default.get default.loadDotenv default.require`

**lua** [config.lua](../../stdlib/lua/hull/config.lua)

`get load_dotenv require`

[Types](../../types/hull/modules/config.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_config_parity.sh`, `stdlib/js/hull/tests/test_stdlib_audit13.js`, `stdlib/js/hull/tests/test_stdlib_audit23.js`, `stdlib/lua/hull/tests/test_stdlib_audit23.lua`.

## hull/crypto@1 · L121

Flags 0. Dependencies encoding.

**js** [mod_crypto.c](../../src/hull/runtime/js/mod_crypto.c)

`crypto crypto.BCRYPT_MAX_ROUNDS crypto.aes256ctr crypto.auth crypto.authVerify crypto.bcryptPbkdf crypto.bcryptPbkdfEnv crypto.box crypto.boxKeypair crypto.boxOpen crypto.chacha20 crypto.constantTimeEq crypto.createSha256 crypto.ed25519Keypair crypto.ed25519Sign crypto.ed25519Verify crypto.gcmOpen crypto.gcmSeal crypto.hashPassword crypto.hmacSha1 crypto.hmacSha256 crypto.hmacSha256Verify crypto.keyFromEnv crypto.poly1305 crypto.random crypto.randomToken crypto.rsaPrivatePem crypto.secretbox crypto.secretboxOpen crypto.sha1 crypto.sha256 crypto.sha512 crypto.sign crypto.verify crypto.verifyPassword crypto.x25519 crypto.x25519Keypair crypto.x509PubkeyPem`

**lua** [mod_crypto.c](../../src/hull/runtime/lua/mod_crypto.c)

`BCRYPT_MAX_ROUNDS aes256ctr auth auth_verify bcrypt_pbkdf bcrypt_pbkdf_env box box_keypair box_open chacha20 constant_time_eq create_sha256 ed25519_keypair ed25519_sign ed25519_verify gcm_open gcm_seal hash_password hmac_sha1 hmac_sha256 hmac_sha256_verify key_from_env poly1305 random random_token rsa_private_pem secretbox secretbox_open sha1 sha256 sha512 sign verify verify_password x25519 x25519_keypair x509_pubkey_pem`

[Types](../../types/hull/modules/crypto.d.ts) · Native candidates [crypto.c](../../src/hull/cap/crypto.c) [crypto_aead_mbedtls.c](../../src/hull/cap/crypto_aead_mbedtls.c) [crypto_asym_mbedtls.c](../../src/hull/cap/crypto_asym_mbedtls.c) [crypto_hmac_mbedtls.c](../../src/hull/cap/crypto_hmac_mbedtls.c) [crypto_key.c](../../src/hull/cap/crypto_key.c)

Test leads `tests/hull/cap/test_crypto.c`, `tests/e2e_tui.sh`, `tests/e2e_agent.sh`, `tests/e2e_build.sh`, `tests/e2e_mysql.sh`.

## hull/crypto/envelope@1 · L133

Flags 0. Dependencies crypto json.

**js** [envelope.js](../../stdlib/js/hull/crypto/envelope.js)

`envelope envelope.sign envelope.verify`

**lua** [envelope.lua](../../stdlib/lua/hull/crypto/envelope.lua)

`sign verify`

[Types](../../types/hull/modules/crypto.envelope.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_token_interop.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/crypto/hkdf@1 · L142

Flags 0. Dependencies crypto.

**js** [hkdf.js](../../stdlib/js/hull/crypto/hkdf.js)

`default default.HASH_LEN default.MAX_LENGTH default.derive default.expand default.extract hkdf hkdf.HASH_LEN hkdf.MAX_LENGTH hkdf.derive hkdf.expand hkdf.extract`

**lua** [hkdf.lua](../../stdlib/lua/hull/crypto/hkdf.lua)

`HASH_LEN MAX_LENGTH derive expand extract`

[Types](../../types/hull/modules/crypto.hkdf.d.ts) · See binding, library or dependencies.

Test leads `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/crypto/otp@1 · L151

Flags 0. Dependencies crypto.

**js** [otp.js](../../stdlib/js/hull/crypto/otp.js)

`default default.hotp default.step otp otp.hotp otp.step`

**lua** [otp.lua](../../stdlib/lua/hull/crypto/otp.lua)

`hotp step`

[Types](../../types/hull/modules/crypto.otp.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/crypto/sealbox@1 · L162

Flags 0. Dependencies crypto.

**js** [sealbox.js](../../stdlib/js/hull/crypto/sealbox.js)

`default default.MAC_LEN default.MIN_LEN default.NONCE_LEN default.VERSION_LEN default.keyring default.keyringFromEnv default.open default.openUnversioned default.seal sealbox sealbox.MAC_LEN sealbox.MIN_LEN sealbox.NONCE_LEN sealbox.VERSION_LEN sealbox.keyring sealbox.keyringFromEnv sealbox.open sealbox.openUnversioned sealbox.seal`

**lua** [sealbox.lua](../../stdlib/lua/hull/crypto/sealbox.lua)

`MAC_LEN MIN_LEN NONCE_LEN VERSION_LEN keyring keyring_from_env open open_unversioned seal`

[Types](../../types/hull/modules/crypto.sealbox.d.ts) · See binding, library or dependencies.

Test leads `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_totp_audit26.js`, `stdlib/js/hull/tests/test_stdlib_audit15.js`, `stdlib/js/hull/tests/test_stdlib_audit16.js`.

## hull/csv@1 · L168

Flags 0. Dependencies none.

**js** [csv.js](../../stdlib/js/hull/csv.js)

`csv csv.encode csv.parse`

**lua** [csv.lua](../../stdlib/lua/hull/csv.lua)

`encode parse`

[Types](../../types/hull/modules/csv.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_csv.js`, `stdlib/lua/hull/tests/test_csv.lua`, `tests/e2e_compute.sh`, `tests/e2e_migrate.sh`, `tests/hull/cap/test_db.c`.

## hull/db@1 · L173

Flags DB. Dependencies none.

**js** [mod_db.c](../../src/hull/runtime/js/mod_db.c) [mod_db_udf.c](../../src/hull/runtime/js/mod_db_udf.c) [worker_db.c](../../src/hull/runtime/js/worker_db.c)

`db db.connect db.default db.open`

**lua** [mod_db.c](../../src/hull/runtime/lua/mod_db.c) [mod_db_udf.c](../../src/hull/runtime/lua/mod_db_udf.c) [worker_db.c](../../src/hull/runtime/lua/worker_db.c)

`connect default open`

[Types](../../types/hull/modules/db.d.ts) · Native candidates [db.c](../../src/hull/cap/db.c) [db_common.c](../../src/hull/cap/db_common.c) [db_duckdb.c](../../src/hull/cap/db_duckdb.c) [db_dynamic.c](../../src/hull/cap/db_dynamic.c) [db_internal.c](../../src/hull/cap/db_internal.c) [db_live_files.c](../../src/hull/cap/db_live_files.c) [db_mysql.c](../../src/hull/cap/db_mysql.c) [db_postgres.c](../../src/hull/cap/db_postgres.c) [db_registry.c](../../src/hull/cap/db_registry.c) [db_select.c](../../src/hull/cap/db_select.c) [db_session_sql.c](../../src/hull/cap/db_session_sql.c) [db_sqlite.c](../../src/hull/cap/db_sqlite.c) [db_transport.c](../../src/hull/cap/db_transport.c) [db_udf.c](../../src/hull/cap/db_udf.c)

Test leads `tests/e2e_sandbox.sh`, `tests/e2e_db_internal.sh`, `tests/e2e_internal_db.sh`, `tests/hull/cap/test_db.c`, `tests/e2e_feature_duckdb.sh`.

## hull/email@1 · L178

Flags 0. Dependencies http-client smtp log json.

**js** [email.js](../../stdlib/js/hull/email.js)

`email email.send`

**lua** [email.lua](../../stdlib/lua/hull/email.lua)

`send`

[Types](../../types/hull/modules/email.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_email.sh`, `stdlib/js/hull/tests/test_email.js`, `stdlib/lua/hull/tests/test_email.lua`, `tests/e2e_refusal_codes.sh`, `tests/hull/runtime/js/test_js.c`.

## hull/encoding@1 · L198

Flags 0. Dependencies none.

**js** [encoding.js](../../stdlib/js/hull/encoding.js) [mod_encoding.c](../../src/hull/runtime/js/mod_encoding.c)

`default default.base32 default.base32.decode default.base32.encode default.base32.why default.base64 default.base64.decode default.base64.encode default.base64.why default.bytes default.bytes.fromBuffer default.bytes.toU8 default.hex default.hex.decode default.hex.encode default.hex.why default.url default.url.decode default.url.encode default.utf8 default.utf8.decode default.utf8.encode default.utf8.why encoding encoding.base32 encoding.base32.decode encoding.base32.encode encoding.base32.why encoding.base64 encoding.base64.decode encoding.base64.encode encoding.base64.why encoding.bytes encoding.bytes.fromBuffer encoding.bytes.toU8 encoding.hex encoding.hex.decode encoding.hex.encode encoding.hex.why encoding.url encoding.url.decode encoding.url.encode encoding.utf8 encoding.utf8.decode encoding.utf8.encode encoding.utf8.why`

**lua** [encoding.lua](../../stdlib/lua/hull/encoding.lua) [mod_encoding.c](../../src/hull/runtime/lua/mod_encoding.c)

`base32 base32.decode base32.encode base64 base64.decode base64.encode hex hex.decode hex.encode url url.decode url.encode utf8 utf8.decode utf8.encode`

[Types](../../types/hull/modules/encoding.d.ts) · Native candidates [base64.c](../../src/hull/utils/base64.c) [hex.c](../../src/hull/utils/hex.c)

Test leads `stdlib/js/hull/tests/test_encoding.js`, `stdlib/lua/hull/tests/test_encoding.lua`, `tests/e2e_mysql.sh`, `tests/hull/test_url.c`, `tests/e2e_multipart.sh`.

## hull/env@1 · L203

Flags ENV. Dependencies none.

**js** [mod_env.c](../../src/hull/runtime/js/mod_env.c)

`env env.allowed env.get`

**lua** [mod_env.c](../../src/hull/runtime/lua/mod_env.c)

`allowed get`

[Types](../../types/hull/modules/env.d.ts) · Native candidates [env.c](../../src/hull/cap/env.c)

Test leads `tests/hull/cap/test_env.c`, `tests/e2e_plugins.sh`, `tests/e2e_http_stream.sh`, `tests/e2e_tool_escape.sh`, `tests/e2e_ssh_key_passphrase.sh`.

## hull/exec@1 · L213

Flags EXEC. Dependencies none.

**js** [mod_exec.c](../../src/hull/runtime/js/mod_exec.c)

`exec section required (source note, direct probe failed)`

**lua** [mod_exec.c](../../src/hull/runtime/lua/mod_exec.c)

`exec section required (source note, direct probe failed)`

[Types](../../types/hull/modules/exec.d.ts) · Native candidates [exec.c](../../src/hull/cap/exec.c) [exec_broker.c](../../src/hull/cap/exec_broker.c) [exec_broker_linux.c](../../src/hull/cap/exec_broker_linux.c) [exec_broker_macos.c](../../src/hull/cap/exec_broker_macos.c) [exec_child.c](../../src/hull/cap/exec_child.c)

Test leads `tests/e2e_exec.sh`, `tests/e2e_exec_broker.sh`, `tests/e2e_exec_stream.sh`, `tests/hull/cap/test_exec.c`, `tests/e2e_exec_broker_macos.sh`.

## hull/fs@1 · L218

Flags FS. Dependencies none.

**js** [mod_fs.c](../../src/hull/runtime/js/mod_fs.c)

`fs fs.list fs.mmap fs.read fs.stat fs.write`

**lua** [mod_fs.c](../../src/hull/runtime/lua/mod_fs.c)

`list mmap read stat write`

[Types](../../types/hull/modules/fs.d.ts) · Native candidates [fs.c](../../src/hull/cap/fs.c) [fs_policy.c](../../src/hull/cap/fs_policy.c) [fs_resolve.c](../../src/hull/cap/fs_resolve.c) [fs_util.c](../../src/hull/shared/fs_util.c)

Test leads `tests/hull/cap/test_fs.c`, `tests/hull/cap/test_fs_authz.c`, `tests/hull/cap/test_fs_policy.c`, `tests/hull/cap/test_fs_statlist.c`, `tests/e2e_cli.sh`.

## hull/gpu@1 · L223

Flags GPU. Dependencies none.

**js** [mod_gpu.c](../../src/hull/runtime/js/mod_gpu.c)

`GPU disabled (source note, direct probe failed)`

**lua** [mod_gpu.c](../../src/hull/runtime/lua/mod_gpu.c)

`GPU disabled (source note, direct probe failed)`

[Types](../../types/hull/modules/gpu.d.ts) · Native candidates [gpu.c](../../src/hull/cap/gpu.c) [gpu_feature.c](../../src/hull/cap/gpu_feature.c) [gpu_helper.c](../../src/hull/cap/gpu_helper.c) [gpu_setup.c](../../src/hull/cap/gpu_setup.c) [gpu_shader_policy.c](../../src/hull/cap/gpu_shader_policy.c) [gpu_wgpu.c](../../src/hull/cap/gpu_wgpu.c)

Test leads `tests/e2e_feature_gpu.sh`, `tests/hull/cap/test_gpu.c`, `tests/e2e_gpu_hull_test.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/http-client@1 · L233

Flags HOSTS | HTTP_CLIENT. Dependencies none.

**js** [mod_http_client.c](../../src/hull/runtime/js/mod_http_client.c)

`httpClient httpClient.async httpClient.async.delete httpClient.async.get httpClient.async.patch httpClient.async.post httpClient.async.put httpClient.async.request httpClient.async.stream httpClient.delete httpClient.get httpClient.patch httpClient.post httpClient.put httpClient.request`

**lua** [mod_http_client.c](../../src/hull/runtime/lua/mod_http_client.c)

`async async.delete async.get async.patch async.post async.put async.request async.stream delete get patch post put request`

[Types](../../types/hull/modules/http-client.d.ts) · Native candidates [http.c](../../src/hull/cap/http.c) [http_async.c](../../src/hull/cap/http_async.c) [http_feature.c](../../src/hull/cap/http_feature.c) [http_stream.c](../../src/hull/cap/http_stream.c) [http_unix.c](../../src/hull/shared/http_unix.c)

Test leads `tests/e2e_cli.sh`, `tests/e2e_compute.sh`, `tests/e2e_migrate.sh`, `tests/e2e_ca_bundle.sh`, `tests/e2e_host_port.sh`.

## hull/http-server@1 · L253

Flags HTTP_SERVER. Dependencies none.

**js** [mod_http_server.c](../../src/hull/runtime/js/mod_http_server.c) [dispatch.c](../../src/hull/runtime/js/dispatch.c) [bindings.c](../../src/hull/runtime/js/bindings.c) [bindings_response.c](../../src/hull/runtime/js/bindings_response.c) [mod_request.c](../../src/hull/runtime/js/mod_request.c) [mod_app.c](../../src/hull/runtime/js/mod_app.c) [res_stream.c](../../src/hull/runtime/js/res_stream.c) [req_signal.c](../../src/hull/runtime/js/req_signal.c) [routes.c](../../src/hull/runtime/js/routes.c)

`httpServer httpServer.stats`

**lua** [mod_http_server.c](../../src/hull/runtime/lua/mod_http_server.c) [dispatch.c](../../src/hull/runtime/lua/dispatch.c) [bindings.c](../../src/hull/runtime/lua/bindings.c) [bindings_response.c](../../src/hull/runtime/lua/bindings_response.c) [mod_request.c](../../src/hull/runtime/lua/mod_request.c) [mod_app.c](../../src/hull/runtime/lua/mod_app.c) [res_stream.c](../../src/hull/runtime/lua/res_stream.c) [req_signal.c](../../src/hull/runtime/lua/req_signal.c) [routes.c](../../src/hull/runtime/lua/routes.c)

`stats`

[Types](../../types/hull/modules/http-server.d.ts) · Native candidates [body.c](../../src/hull/cap/body.c) [res_stream.c](../../src/hull/cap/res_stream.c)

Test leads `tests/e2e_cli.sh`, `tests/e2e_tui.sh`, `tests/e2e_exec.sh`, `tests/e2e_musl.sh`, `tests/e2e_smtp.sh`.

## hull/i18n@1 · L258

Flags 0. Dependencies none.

**js** [i18n.js](../../stdlib/js/hull/i18n.js)

`i18n i18n.currency i18n.currencyIn i18n.date i18n.dateIn i18n.detect i18n.load i18n.locale i18n.number i18n.numberIn i18n.reset i18n.t i18n.tIn`

**lua** [i18n.lua](../../stdlib/lua/hull/i18n.lua)

`currency currency_in date date_in detect load locale number number_in reset t t_in`

[Types](../../types/hull/modules/i18n.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_i18n.js`, `stdlib/lua/hull/tests/test_i18n.lua`, `tests/hull/runtime/js/test_js.c`, `tests/e2e_typescript_examples.sh`, `tests/hull/runtime/lua/test_lua.c`.

## hull/image@1 · L263

Flags IMAGE. Dependencies none.

**js** [mod_image.c](../../src/hull/runtime/js/mod_image.c)

`image image.decode image.encode image.fromBuffer image.fromWasm image.new image.toWasm`

**lua** [mod_image.c](../../src/hull/runtime/lua/mod_image.c)

`decode encode from_buffer from_wasm new to_wasm`

[Types](../../types/hull/modules/image.d.ts) · Native candidates [image.c](../../src/hull/cap/image.c) [image_stb.c](../../src/hull/cap/image_stb.c)

Test leads `tests/e2e_feature_image.sh`, `tests/hull/cap/test_image.c`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/inspect@1 · L268

Flags 0. Dependencies none.

**js** CLI only

`no application import found (source note, direct probe failed)`

**lua** CLI only

`no application import found (source note, direct probe failed)`

CLI only · stdlib/cli/lua/hull/inspect.lua and src/hull/commands/inspect.c.

Test leads unassigned.

## hull/jobs@1 · L276

Flags 0. Dependencies db time json crypto encoding.

**js** [jobs.js](../../stdlib/js/hull/jobs.js)

`DEAD DEAD._hullJobsOutcome DISCARD DISCARD._hullJobsOutcome RETRY RETRY._hullJobsOutcome cancel claim cleanup cron dead default default.DEAD default.DEAD._hullJobsOutcome default.DISCARD default.DISCARD._hullJobsOutcome default.RETRY default.RETRY._hullJobsOutcome default.await default.cancel default.claim default.cleanup default.cron default.dead default.default default.enqueue default.enqueueMany default.events default.get default.handler default.heartbeat default.history default.init default.limit default.metrics default.on default.pause default.progress default.purge default.reap default.result default.resume default.retry default.runWorker default.signal default.start default.stats default.stop default.subscribe default.uncron default.unsubscribe default.work default.workflow default.workflowStatus enqueue enqueueMany events get handler heartbeat history init jobs jobs.DEAD jobs.DEAD._hullJobsOutcome jobs.DISCARD jobs.DISCARD._hullJobsOutcome jobs.RETRY jobs.RETRY._hullJobsOutcome jobs.await jobs.cancel jobs.claim jobs.cleanup jobs.cron jobs.dead jobs.default jobs.enqueue jobs.enqueueMany jobs.events jobs.get jobs.handler jobs.heartbeat jobs.history jobs.init jobs.limit jobs.metrics jobs.on jobs.pause jobs.progress jobs.purge jobs.reap jobs.result jobs.resume jobs.retry jobs.runWorker jobs.signal jobs.start jobs.stats jobs.stop jobs.subscribe jobs.uncron jobs.unsubscribe jobs.work jobs.workflow jobs.workflowStatus limit metrics on pause progress purge reap result resume retry runWorker signal start stats stop subscribe uncron unsubscribe work workflow workflowStatus`

**lua** [jobs.lua](../../stdlib/lua/hull/jobs.lua)

`DEAD DISCARD RETRY await cancel claim cleanup cron dead default enqueue enqueue_many events get handler heartbeat history init limit metrics on pause progress purge reap result resume retry run_worker signal start stats stop subscribe uncron unsubscribe work workflow workflow_status`

[Types](../../types/hull/modules/jobs.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_jobs.sh`, `stdlib/js/hull/tests/test_jobs_hooks.js`, `stdlib/lua/hull/tests/test_jobs_hooks.lua`, `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`.

## hull/json@1 · L291

Flags 0. Dependencies none.

**js** [mod_json.c](../../src/hull/runtime/js/mod_json.c)

`json json.decode json.encode`

**lua** [json.lua](../../stdlib/lua/hull/json.lua)

`_version decode encode`

[Types](../../types/hull/modules/json.d.ts) · See binding, library or dependencies.

Test leads `stdlib/lua/hull/tests/test_json.lua`, `tests/e2e_cli.sh`, `tests/e2e_mcp.sh`, `tests/e2e_agent.sh`, `tests/e2e_build.sh`.

## hull/jwt@1 · L298

Flags 0. Dependencies crypto json time.

**js** [jwt.js](../../stdlib/js/hull/jwt.js)

`jwt jwt.decode jwt.sign jwt.verify`

**lua** [jwt.lua](../../stdlib/lua/hull/jwt.lua)

`decode sign verify`

[Types](../../types/hull/modules/jwt.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_jwt_asym.sh`, `tests/e2e_token_interop.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `tests/hull/frontend/test_js_parser.c`.

## hull/kv@1 · L312

Flags 0. Dependencies time db crypto/sealbox.

**js** [kv.js](../../stdlib/js/hull/kv.js) [mod_kv.c](../../src/hull/runtime/js/mod_kv.c)

`default default._VERSION default.open kv kv._VERSION kv.open`

**lua** [kv.lua](../../stdlib/lua/hull/kv.lua) [mod_kv.c](../../src/hull/runtime/lua/mod_kv.c)

`_VERSION open`

[Types](../../types/hull/modules/kv.d.ts) · Native candidates [kv.c](../../src/hull/cap/kv.c) [kv_dynamic.c](../../src/hull/cap/kv_dynamic.c) [kv_feature.c](../../src/hull/cap/kv_feature.c)

Test leads `tests/e2e_kv.sh`, `stdlib/js/hull/tests/test_kv_cache.js`, `stdlib/lua/hull/tests/test_kv_cache.lua`, `tests/e2e_valkey.sh`, `tests/e2e_feature_valkey.sh`.

## hull/log@1 · L323

Flags 0. Dependencies none.

**js** [mod_log.c](../../src/hull/runtime/js/mod_log.c)

`log log.debug log.error log.info log.record log.warn`

**lua** [mod_log.c](../../src/hull/runtime/lua/mod_log.c)

`debug error info record warn`

[Types](../../types/hull/modules/log.d.ts) · Native candidates [log_lock.c](../../src/hull/shared/log_lock.c)

Test leads `tests/e2e_log_record.sh`, `tests/e2e_logx_parity.sh`, `tests/e2e_cli.sh`, `tests/e2e_smtp.sh`, `tests/e2e_compute.sh`.

## hull/logx@1 · L330

Flags 0. Dependencies log.

**js** [logx.js](../../stdlib/js/hull/logx.js)

`default default.debug default.error default.fields default.info default.warn default.with logx logx.debug logx.error logx.fields logx.info logx.warn logx.with`

**lua** [logx.lua](../../stdlib/lua/hull/logx.lua)

`debug error fields info warn with`

[Types](../../types/hull/modules/logx.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_logx_parity.sh`, `stdlib/js/hull/tests/test_stdlib_audit10.js`, `stdlib/lua/hull/tests/test_stdlib_audit10.lua`.

## hull/mime@1 · L339

Flags 0. Dependencies none.

**js** [mod_mime.c](../../src/hull/runtime/js/mod_mime.c)

`mime mime.sniff`

**lua** [mod_mime.c](../../src/hull/runtime/lua/mod_mime.c)

`sniff`

[Types](../../types/hull/modules/mime.d.ts) · Native candidates [mime.c](../../src/hull/cap/mime.c)

Test leads `tests/hull/cap/test_mime.c`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/net/unix-socket@1 · L352

Flags UNIX_SOCKET. Dependencies none.

**js** [mod_unix_socket.c](../../src/hull/runtime/js/mod_unix_socket.c)

`socket paths required (source note, direct probe failed)`

**lua** [mod_unix_socket.c](../../src/hull/runtime/lua/mod_unix_socket.c)

`socket paths required (source note, direct probe failed)`

[Types](../../types/hull/modules/net.unix-socket.d.ts) · Native candidates [unix_sock.c](../../src/hull/cap/unix_sock.c) [unix_sock_op.c](../../src/hull/cap/unix_sock_op.c)

Test leads `tests/e2e_unix_exchange.sh`.

## hull/path@1 · L364

Flags 0. Dependencies none.

**js** [path.js](../../stdlib/js/hull/path.js)

`path path.basename path.dirname path.extension path.isAbsolute path.isWithin path.join path.normalize path.relative path.stem`

**lua** [path.lua](../../stdlib/lua/hull/path.lua)

`basename dirname extension is_absolute is_within join normalize relative stem`

[Types](../../types/hull/modules/path.d.ts) · Native candidates [path_normalize.c](../../src/hull/utils/path_normalize.c)

Test leads `tests/e2e_path_parity.sh`.

## hull/qrcode@1 · L376

Flags 0. Dependencies none.

**js** [qrcode.js](../../stdlib/js/hull/qrcode.js)

`qrcode qrcode.encode qrcode.svg`

**lua** [qrcode.lua](../../stdlib/lua/hull/qrcode.lua)

`encode svg`

[Types](../../types/hull/modules/qrcode.d.ts) · See binding, library or dependencies.

Test leads `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_stdlib_audit10.js`, `stdlib/lua/hull/tests/test_stdlib_audit10.lua`.

## hull/retry@1 · L384

Flags 0. Dependencies crypto.

**js** [retry.js](../../stdlib/js/hull/retry.js)

`default default.backoff default.run retry retry.backoff retry.run`

**lua** [retry.lua](../../stdlib/lua/hull/retry.lua)

`backoff run`

[Types](../../types/hull/modules/retry.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_retry.sh`, `tests/e2e_refusal_codes.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_stdlib_audit39.js`.

## hull/search@1 · L389

Flags 0. Dependencies db.

**js** [search.js](../../stdlib/js/hull/search.js)

`search search.createIndex search.dropIndex search.index search.query search.reindex search.remove`

**lua** [search.lua](../../stdlib/lua/hull/search.lua)

`create_index drop_index index query reindex remove`

[Types](../../types/hull/modules/search.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_search.js`, `stdlib/lua/hull/tests/test_search.lua`, `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`, `tests/e2e_db_internal.sh`.

## hull/smtp@1 · L395

Flags HOSTS | HTTP_CLIENT. Dependencies none.

**js** [mod_smtp.c](../../src/hull/runtime/js/mod_smtp.c)

`smtp smtp.send`

**lua** [mod_smtp.c](../../src/hull/runtime/lua/mod_smtp.c)

`send`

[Types](../../types/hull/modules/smtp.d.ts) · Native candidates [smtp.c](../../src/hull/cap/smtp.c) [smtp_admit.c](../../src/hull/cap/smtp_admit.c) [smtp_async.c](../../src/hull/cap/smtp_async.c) [smtp_inflight.c](../../src/hull/cap/smtp_inflight.c) [smtp_op.c](../../src/hull/cap/smtp_op.c) [smtp_submit.c](../../src/hull/cap/smtp_submit.c) [smtp_tls.c](../../src/hull/cap/smtp_tls.c) [smtp_transport.c](../../src/hull/cap/smtp_transport.c) [smtp_worker.c](../../src/hull/cap/smtp_worker.c)

Test leads `tests/e2e_smtp.sh`, `tests/hull/cap/test_smtp.c`, `tests/e2e_smtp_link_seam.sh`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/lua/hull/tests/test_email.lua`.

## hull/sse-client@1 · L405

Flags HTTP_CLIENT | HOSTS. Dependencies http-client.

**js** [sse-client.js](../../stdlib/js/hull/sse-client.js)

`default default.events default.parser sseClient sseClient.events sseClient.parser`

**lua** [sse-client.lua](../../stdlib/lua/hull/sse-client.lua)

`events parser`

[Types](../../types/hull/modules/sse-client.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_sse_client.js`, `stdlib/lua/hull/tests/test_sse_client.lua`, `tests/e2e_http_stream.sh`.

## hull/ssh@1 · L422

Flags NET. Dependencies crypto encoding fs time.

**js** [ssh.js](../../stdlib/js/hull/ssh.js) [mod_ssh.c](../../src/hull/runtime/js/mod_ssh.c)

`default default.CONNECT_TIMEOUT_MS default.acceptHost default.connect default.fileStore default.fingerprint default.forgetHost default.kvStore default.loadKey default.memoryStore default.pendingTrust ssh ssh.CONNECT_TIMEOUT_MS ssh.acceptHost ssh.connect ssh.fileStore ssh.fingerprint ssh.forgetHost ssh.kvStore ssh.loadKey ssh.memoryStore ssh.pendingTrust`

**lua** [ssh.lua](../../stdlib/lua/hull/ssh.lua) [mod_ssh.c](../../src/hull/runtime/lua/mod_ssh.c)

`CONNECT_TIMEOUT_MS accept_host connect file_store fingerprint forget_host kv_store load_key memory_store pending_trust`

[Types](../../types/hull/modules/ssh.d.ts) · Native candidates [ssh.c](../../src/hull/cap/ssh.c) [ssh_policy.c](../../src/hull/cap/ssh_policy.c)

Test leads `tests/e2e_ssh_parity.sh`, `tests/e2e_ssh_tunnel.sh`, `tests/hull/cap/test_ssh.c`, `tests/e2e_ssh_key_passphrase.sh`, `stdlib/js/hull/tests/test_ssh_kex.js`.

## hull/template@1 · L449

Flags 0. Dependencies json.

**js** [template.js](../../stdlib/js/hull/template.js) [mod_template.c](../../src/hull/runtime/js/mod_template.c)

`template template.clearCache template.compile template.render template.renderString`

**lua** [template.lua](../../stdlib/lua/hull/template.lua) [mod_template.c](../../src/hull/runtime/lua/mod_template.c)

`clear_cache compile render render_string`

[Types](../../types/hull/modules/template.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_template_parity.sh`, `tests/e2e_cli.sh`, `tests/e2e_agent.sh`, `tests/e2e_compute.sh`, `tests/e2e_migrate.sh`.

## hull/time@1 · L455

Flags 0. Dependencies none.

**js** [mod_time.c](../../src/hull/runtime/js/mod_time.c)

`time time.clock time.date time.datetime time.now time.nowMs`

**lua** [mod_time.c](../../src/hull/runtime/lua/mod_time.c)

`clock date datetime now now_ms`

[Types](../../types/hull/modules/time.d.ts) · Native candidates [time.c](../../src/hull/cap/time.c)

Test leads `tests/hull/cap/test_time.c`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `tests/e2e_jobs.sh`, `tests/e2e_mysql.sh`.

## hull/timers@1 · L467

Flags 0. Dependencies none.

**js** [mod_app.c](../../src/hull/runtime/js/mod_app.c) [timers.c](../../src/hull/runtime/js/timers.c)

`app.every app.daily (source note, direct probe failed)`

**lua** [mod_app.c](../../src/hull/runtime/lua/mod_app.c) [timers.c](../../src/hull/runtime/lua/timers.c)

`app.every app.daily (source note, direct probe failed)`

[Types](../../types/hull/app.d.ts) · Native candidates [time.c](../../src/hull/cap/time.c)

Test leads `tests/fixtures/generation_js/tests/test_app.js`, `tests/fixtures/generation_lua/tests/test_app.lua`, `tests/fixtures/plugin_demo/app_gen_js/tests/test_app.js`, `tests/fixtures/plugin_demo/app_gen_lua/tests/test_app.lua`, `tests/e2e_timers.sh`.

## hull/tui@1 · L472

Flags TUI. Dependencies none.

**js** [tui.js](../../stdlib/js/hull/tui.js) [mod_tui.c](../../src/hull/runtime/js/mod_tui.c)

`tui capability required (source note, direct probe failed)`

**lua** [tui.lua](../../stdlib/lua/hull/tui.lua) [mod_tui.c](../../src/hull/runtime/lua/mod_tui.c)

`tui capability required (source note, direct probe failed)`

[Types](../../types/hull/modules/tui.d.ts) · Native candidates [tui.c](../../src/hull/cap/tui.c) [tui_feature.c](../../src/hull/cap/tui_feature.c) [tui_input.c](../../src/hull/cap/tui_input.c) [tui_width.c](../../src/hull/cap/tui_width.c)

Test leads `tests/e2e_tui.sh`, `tests/e2e_feature_tui.sh`, `tests/e2e_js_runs.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/uuid@1 · L481

Flags 0. Dependencies crypto encoding time.

**js** [uuid.js](../../stdlib/js/hull/uuid.js)

`default default.v4 default.v7 uuid uuid.v4 uuid.v7`

**lua** [uuid.lua](../../stdlib/lua/hull/uuid.lua)

`v4 v7`

[Types](../../types/hull/modules/uuid.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_uuid.sh`.

## hull/validate@1 · L486

Flags 0. Dependencies none.

**js** [validate.js](../../stdlib/js/hull/validate.js)

`validate validate.check`

**lua** [validate.lua](../../stdlib/lua/hull/validate.lua)

`check`

[Types](../../types/hull/modules/validate.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_validate_parity.sh`, `stdlib/js/hull/tests/test_validate.js`, `stdlib/lua/hull/tests/test_validate.lua`, `tests/e2e_compute.sh`, `tests/e2e_migrate.sh`.

## hull/web/attachment-serve@1 · L503

Flags 0. Dependencies attachment blob encoding http-server.

**js** [attachment-serve.js](../../stdlib/js/hull/web/attachment-serve.js)

`attachmentServe attachmentServe.serve`

**lua** [attachment-serve.lua](../../stdlib/lua/hull/web/attachment-serve.lua)

`serve`

[Types](../../types/hull/modules/web.attachment-serve.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_attachment.sh`.

## hull/web/auth-flows@1 · L518

Flags HTTP_SERVER | DB. Dependencies http-server db crypto/envelope crypto time web/pwned web/middleware/audit-log web/middleware/ratelimit log.

**js** [auth-flows.js](../../stdlib/js/hull/web/auth-flows.js)

`authFlows authFlows.cleanup authFlows.emailReserved authFlows.init authFlows.routes authFlows.sendMagicLink authFlows.sendPasswordReset authFlows.sendVerifyEmail authFlows.standardUsers authFlows.unlockRecovery`

**lua** [auth-flows.lua](../../stdlib/lua/hull/web/auth-flows.lua)

`cleanup email_reserved init routes send_magic_link send_password_reset send_verify_email standard_users unlock_recovery`

[Types](../../types/hull/modules/web.auth-flows.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/e2e_naming_aliases.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_web_audit9.js`.

## hull/web/auth-health@1 · L554

Flags DB. Dependencies db web/middleware/audit-log web/pwned.

**js** [auth-health.js](../../stdlib/js/hull/web/auth-health.js)

`authHealth authHealth.check authHealth.routes`

**lua** [auth-health.lua](../../stdlib/lua/hull/web/auth-health.lua)

`check routes`

[Types](../../types/hull/modules/web.auth-health.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`.

## hull/web/cookie@1 · L561

Flags 0. Dependencies none.

**js** [cookie.js](../../stdlib/js/hull/web/cookie.js)

`cookie cookie.clear cookie.parse cookie.serialize`

**lua** [cookie.lua](../../stdlib/lua/hull/web/cookie.lua)

`clear parse serialize`

[Types](../../types/hull/modules/web.cookie.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_token_interop.sh`, `tests/hull/runtime/js/test_js.c`, `tests/e2e_csrf_cookie_fallback.sh`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_web_audit9.js`.

## hull/web/flash@1 · L572

Flags 0. Dependencies json web/middleware/session.

**js** [flash.js](../../stdlib/js/hull/web/flash.js)

`flash flash.consume flash.set flash.trigger`

**lua** [flash.lua](../../stdlib/lua/hull/web/flash.lua)

`consume set trigger`

[Types](../../types/hull/modules/web.flash.d.ts) · See binding, library or dependencies.

Test leads unassigned.

## hull/web/form@1 · L578

Flags 0. Dependencies encoding.

**js** [form.js](../../stdlib/js/hull/web/form.js)

`form form.parse`

**lua** [form.lua](../../stdlib/lua/hull/web/form.lua)

`parse`

[Types](../../types/hull/modules/web.form.d.ts) · See binding, library or dependencies.

Test leads `tests/hull/runtime/js/test_js.c`, `stdlib/js/hull/tests/test_form.js`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/lua/hull/tests/test_form.lua`, `stdlib/lua/hull/tests/test_htmx_form.lua`.

## hull/web/htmx@1 · L588

Flags 0. Dependencies template json.

**js** [htmx.js](../../stdlib/js/hull/web/htmx.js)

`default default.boosted default.currentUrl default.escape default.is default.location default.pushUrl default.redirect default.refresh default.replaceUrl default.reswap default.retarget default.target default.trigger default.triggerName htmx htmx.boosted htmx.currentUrl htmx.escape htmx.is htmx.location htmx.pushUrl htmx.redirect htmx.refresh htmx.replaceUrl htmx.reswap htmx.retarget htmx.target htmx.trigger htmx.triggerName`

**lua** [htmx.lua](../../stdlib/lua/hull/web/htmx.lua)

`boosted current_url escape is location push_url redirect refresh replace_url reswap retarget target trigger trigger_name`

[Types](../../types/hull/modules/web.htmx.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_template_parity.sh`, `tests/hull/runtime/js/test_js.c`, `stdlib/js/hull/tests/test_htmx.js`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_toast.js`.

## hull/web/htmx/confirm@1 · L604

Flags 0. Dependencies web/htmx.

**js** [confirm.js](../../stdlib/js/hull/web/htmx/confirm.js)

`confirm confirm.attrs default default.attrs`

**lua** [confirm.lua](../../stdlib/lua/hull/web/htmx/confirm.lua)

`attrs`

[Types](../../types/hull/modules/web.htmx.confirm.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_template_parity.sh`, `stdlib/js/hull/tests/test_confirm.js`, `stdlib/lua/hull/tests/test_confirm.lua`.

## hull/web/htmx/form@1 · L620

Flags 0. Dependencies web/htmx.

**js** [form.js](../../stdlib/js/hull/web/htmx/form.js)

`default default.errors default.fieldAttrs default.fieldError form form.errors form.fieldAttrs form.fieldError`

**lua** [form.lua](../../stdlib/lua/hull/web/htmx/form.lua)

`errors field_attrs field_error`

[Types](../../types/hull/modules/web.htmx.form.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_htmx_form.js`, `stdlib/lua/hull/tests/test_htmx_form.lua`, `stdlib/js/hull/tests/test_stdlib_options_audit26.js`, `stdlib/lua/hull/tests/test_stdlib_options_audit26.lua`.

## hull/web/htmx/inline-edit@1 · L637

Flags 0. Dependencies web/htmx.

**js** [inline-edit.js](../../stdlib/js/hull/web/htmx/inline-edit.js)

`default default.cell default.editor inlineEdit inlineEdit.cell inlineEdit.editor`

**lua** [inline-edit.lua](../../stdlib/lua/hull/web/htmx/inline-edit.lua)

`cell editor`

[Types](../../types/hull/modules/web.htmx.inline-edit.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_htmx_inline_edit.js`, `stdlib/lua/hull/tests/test_htmx_inline_edit.lua`.

## hull/web/htmx/pagination@1 · L648

Flags 0. Dependencies web/htmx web/pagination.

**js** [pagination.js](../../stdlib/js/hull/web/htmx/pagination.js)

`default default.nav pagination pagination.nav`

**lua** [pagination.lua](../../stdlib/lua/hull/web/htmx/pagination.lua)

`nav`

[Types](../../types/hull/modules/web.htmx.pagination.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_htmx.js`, `stdlib/lua/hull/tests/test_htmx_pagination.lua`.

## hull/web/htmx/search@1 · L662

Flags 0. Dependencies web/htmx.

**js** [search.js](../../stdlib/js/hull/web/htmx/search.js)

`default default.inputAttrs default.resultsAttrs search search.inputAttrs search.resultsAttrs`

**lua** [search.lua](../../stdlib/lua/hull/web/htmx/search.lua)

`input_attrs results_attrs`

[Types](../../types/hull/modules/web.htmx.search.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_htmx_search.js`, `stdlib/lua/hull/tests/test_htmx_search.lua`.

## hull/web/htmx/sort@1 · L676

Flags 0. Dependencies web/htmx.

**js** [sort.js](../../stdlib/js/hull/web/htmx/sort.js)

`default default.headerAttrs default.parse sort sort.headerAttrs sort.parse`

**lua** [sort.lua](../../stdlib/lua/hull/web/htmx/sort.lua)

`header_attrs parse`

[Types](../../types/hull/modules/web.htmx.sort.d.ts) · See binding, library or dependencies.

Test leads `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/lua/hull/tests/test_htmx_sort.lua`.

## hull/web/htmx/table@1 · L687

Flags 0. Dependencies web/htmx web/htmx/sort web/htmx/inline-edit.

**js** [table.js](../../stdlib/js/hull/web/htmx/table.js)

`default default.render table table.render`

**lua** [table.lua](../../stdlib/lua/hull/web/htmx/table.lua)

`render`

[Types](../../types/hull/modules/web.htmx.table.d.ts) · See binding, library or dependencies.

Test leads `stdlib/lua/hull/tests/test_htmx_table.lua`.

## hull/web/htmx/toast@1 · L702

Flags 0. Dependencies web/htmx json.

**js** [toast.js](../../stdlib/js/hull/web/htmx/toast.js)

`default default.error default.info default.show default.success default.warning toast toast.error toast.info toast.show toast.success toast.warning`

**lua** [toast.lua](../../stdlib/lua/hull/web/htmx/toast.lua)

`error info show success warning`

[Types](../../types/hull/modules/web.htmx.toast.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_toast.js`, `stdlib/lua/hull/tests/test_toast.lua`.

## hull/web/middleware/audit-log@1 · L719

Flags DB. Dependencies db crypto time json timers log.

**js** [audit-log.js](../../stdlib/js/hull/web/middleware/audit-log.js)

`auditLog auditLog.cleanup auditLog.cleanupStatus auditLog.fingerprint auditLog.init auditLog.isCleanupScheduled auditLog.isNewDevice auditLog.list auditLog.listDevices auditLog.recomputeFingerprints auditLog.record`

**lua** [audit-log.lua](../../stdlib/lua/hull/web/middleware/audit-log.lua)

`cleanup cleanup_status fingerprint init is_cleanup_scheduled is_new_device list list_devices recompute_fingerprints record`

[Types](../../types/hull/modules/web.middleware.audit-log.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`, `tests/e2e_feature_duckdb.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/web/middleware/auth@1 · L734

Flags HTTP_SERVER. Dependencies http-server db crypto web/cookie jwt web/middleware/session.

**js** [auth.js](../../stdlib/js/hull/web/middleware/auth.js)

`auth auth.jwtMiddleware auth.login auth.logout auth.sessionMiddleware`

**lua** [auth.lua](../../stdlib/lua/hull/web/middleware/auth.lua)

`jwt_middleware login logout session_middleware`

[Types](../../types/hull/modules/web.middleware.auth.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_naming_aliases.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_auth_audit44.js`, `stdlib/js/hull/tests/test_stdlib_audit29.js`.

## hull/web/middleware/cors@1 · L742

Flags HTTP_SERVER. Dependencies http-server.

**js** [cors.js](../../stdlib/js/hull/web/middleware/cors.js)

`cors cors.isAllowedOrigin cors.middleware`

**lua** [cors.lua](../../stdlib/lua/hull/web/middleware/cors.lua)

`is_allowed_origin middleware`

[Types](../../types/hull/modules/web.middleware.cors.d.ts) · See binding, library or dependencies.

Test leads unassigned.

## hull/web/middleware/csp@1 · L753

Flags HTTP_SERVER. Dependencies http-server crypto.

**js** [csp.js](../../stdlib/js/hull/web/middleware/csp.js)

`csp csp.htmx csp.nonce csp.strict default default.htmx default.nonce default.strict`

**lua** [csp.lua](../../stdlib/lua/hull/web/middleware/csp.lua)

`htmx nonce strict`

[Types](../../types/hull/modules/web.middleware.csp.d.ts) · See binding, library or dependencies.

Test leads unassigned.

## hull/web/middleware/csrf@1 · L759

Flags HTTP_SERVER. Dependencies http-server crypto time web/cookie.

**js** [csrf.js](../../stdlib/js/hull/web/middleware/csrf.js)

`csrf csrf.generate csrf.middleware csrf.verify`

**lua** [csrf.lua](../../stdlib/lua/hull/web/middleware/csrf.lua)

`generate middleware verify`

[Types](../../types/hull/modules/web.middleware.csrf.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_token_interop.sh`, `tests/e2e_naming_aliases.sh`, `tests/hull/runtime/js/test_js.c`, `tests/e2e_csrf_cookie_fallback.sh`, `tests/hull/runtime/lua/test_lua.c`.

## hull/web/middleware/etag@1 · L770

Flags HTTP_SERVER. Dependencies http-server crypto encoding json.

**js** [etag.js](../../stdlib/js/hull/web/middleware/etag.js)

`etag etag.compute etag.html etag.json etag.matches etag.text`

**lua** [etag.lua](../../stdlib/lua/hull/web/middleware/etag.lua)

`compute html json matches text`

[Types](../../types/hull/modules/web.middleware.etag.d.ts) · See binding, library or dependencies.

Test leads `stdlib/js/hull/tests/test_stdlib_audit13.js`, `stdlib/js/hull/tests/test_stdlib_audit17.js`, `stdlib/lua/hull/tests/test_etag_audit13.lua`, `stdlib/lua/hull/tests/test_stdlib_audit17.lua`.

## hull/web/middleware/health@1 · L777

Flags HTTP_SERVER. Dependencies db http-server time.

**js** [health.js](../../stdlib/js/hull/web/middleware/health.js)

`health health.middleware health.register health.runChecks health.setDb health.unregister`

**lua** [health.lua](../../stdlib/lua/hull/web/middleware/health.lua)

`middleware register run_checks unregister`

[Types](../../types/hull/modules/web.middleware.health.d.ts) · See binding, library or dependencies.

Test leads `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_middleware_audit6.js`.

## hull/web/middleware/idempotency@1 · L786

Flags HTTP_SERVER. Dependencies http-server db crypto encoding json time log.

**js** [idempotency.js](../../stdlib/js/hull/web/middleware/idempotency.js)

`idempotency idempotency.cleanup idempotency.complete idempotency.init idempotency.middleware idempotency.respond idempotency.respondHtml`

**lua** [idempotency.lua](../../stdlib/lua/hull/web/middleware/idempotency.lua)

`cleanup complete init middleware respond respond_html`

[Types](../../types/hull/modules/web.middleware.idempotency.d.ts) · See binding, library or dependencies.

Test leads `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_web_audit9.js`, `stdlib/js/hull/tests/test_auth_audit10.js`, `stdlib/lua/hull/tests/test_web_audit9.lua`.

## hull/web/middleware/inbox@1 · L795

Flags HTTP_SERVER. Dependencies http-server db time.

**js** [inbox.js](../../stdlib/js/hull/web/middleware/inbox.js)

`inbox inbox.checkAndMark inbox.cleanup inbox.init inbox.isDuplicate inbox.markProcessed`

**lua** [inbox.lua](../../stdlib/lua/hull/web/middleware/inbox.lua)

`check_and_mark cleanup init is_duplicate mark_processed`

[Types](../../types/hull/modules/web.middleware.inbox.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_auth_audit10.js`.

## hull/web/middleware/logger@1 · L801

Flags HTTP_SERVER. Dependencies http-server log.

**js** [logger.js](../../stdlib/js/hull/web/middleware/logger.js)

`logger logger.formatLine logger.generateId logger.middleware logger.shouldSkip`

**lua** [logger.lua](../../stdlib/lua/hull/web/middleware/logger.lua)

`format_line generate_id middleware should_skip`

[Types](../../types/hull/modules/web.middleware.logger.d.ts) · See binding, library or dependencies.

Test leads unassigned.

## hull/web/middleware/oauth@1 · L814

Flags HTTP_SERVER | HTTP_CLIENT. Dependencies http-server http-client crypto crypto/envelope web/cookie jwt time log.

**js** [oauth.js](../../stdlib/js/hull/web/middleware/oauth.js)

`oauth oauth.init oauth.routes`

**lua** [oauth.lua](../../stdlib/lua/hull/web/middleware/oauth.lua)

`init routes`

[Types](../../types/hull/modules/web.middleware.oauth.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_naming_aliases.sh`, `stdlib/js/hull/tests/test_web_audit9.js`, `stdlib/js/hull/tests/test_auth_audit44.js`, `stdlib/lua/hull/tests/test_web_audit9.lua`, `stdlib/js/hull/tests/test_stdlib_audit16.js`.

## hull/web/middleware/outbox@1 · L835

Flags HTTP_SERVER. Dependencies http-server db http-client json time.

**js** [outbox.js](../../stdlib/js/hull/web/middleware/outbox.js)

`outbox outbox.cleanup outbox.enqueue outbox.flush outbox.flushIfNeeded outbox.init outbox.middleware outbox.stats`

**lua** [outbox.lua](../../stdlib/lua/hull/web/middleware/outbox.lua)

`cleanup enqueue flush flush_if_needed init middleware stats`

[Types](../../types/hull/modules/web.middleware.outbox.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`, `tests/e2e_refusal_codes.sh`, `tests/e2e_feature_duckdb.sh`, `stdlib/js/hull/tests/test_stdlib_audit17.js`.

## hull/web/middleware/ratelimit@1 · L842

Flags HTTP_SERVER. Dependencies http-server time cache.

**js** [ratelimit.js](../../stdlib/js/hull/web/middleware/ratelimit.js)

`ratelimit ratelimit.check ratelimit.middleware`

**lua** [ratelimit.lua](../../stdlib/lua/hull/web/middleware/ratelimit.lua)

`check middleware`

[Types](../../types/hull/modules/web.middleware.ratelimit.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_ratelimit_parity.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_web_audit9.js`, `stdlib/lua/hull/tests/test_web_audit9.lua`.

## hull/web/middleware/rbac@1 · L849

Flags HTTP_SERVER. Dependencies http-server db.

**js** [rbac.js](../../stdlib/js/hull/web/middleware/rbac.js)

`rbac rbac.assign rbac.definePermission rbac.defineRole rbac.grant rbac.hasAnyPermission rbac.hasAnyRole rbac.hasPermission rbac.hasRole rbac.init rbac.permissions rbac.requirePermission rbac.requireRole rbac.revoke rbac.roles rbac.ungrant`

**lua** [rbac.lua](../../stdlib/lua/hull/web/middleware/rbac.lua)

`assign define_permission define_role grant has_any_permission has_any_role has_permission has_role init permissions require_permission require_role revoke roles ungrant`

[Types](../../types/hull/modules/web.middleware.rbac.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`, `tests/e2e_internal_db.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/web/middleware/session@1 · L855

Flags HTTP_SERVER. Dependencies http-server db crypto json time timers log.

**js** [session.js](../../stdlib/js/hull/web/middleware/session.js)

`session session.cleanup session.create session.destroy session.destroyAll session.destroyOthers session.destroyRef session.init session.listForUser session.load session.loginHandler session.logoutHandler session.rotate session.update`

**lua** [session.lua](../../stdlib/lua/hull/web/middleware/session.lua)

`cleanup create destroy destroy_all destroy_others destroy_ref init list_for_user load login_handler logout_handler rotate update`

[Types](../../types/hull/modules/web.middleware.session.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`, `tests/e2e_db_internal.sh`, `tests/e2e_internal_db.sh`, `tests/e2e_manifest_readers.sh`.

## hull/web/middleware/totp@1 · L872

Flags HTTP_SERVER | DB. Dependencies http-server db crypto qrcode time crypto/sealbox crypto/otp timers log.

**js** [totp.js](../../stdlib/js/hull/web/middleware/totp.js)

`totp totp.cleanup totp.confirm totp.disable totp.enroll totp.enrolled totp.init totp.lockoutRemaining totp.rekey totp.rekeyStatus totp.verify totp.verifyWithKind`

**lua** [totp.lua](../../stdlib/lua/hull/web/middleware/totp.lua)

`cleanup confirm disable enroll enrolled init lockout_remaining rekey rekey_status verify verify_with_kind`

[Types](../../types/hull/modules/web.middleware.totp.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`, `stdlib/js/hull/tests/test_totp_audit26.js`, `stdlib/js/hull/tests/test_totp_audit28.js`.

## hull/web/middleware/transaction@1 · L884

Flags HTTP_SERVER. Dependencies http-server db.

**js** [transaction.js](../../stdlib/js/hull/web/middleware/transaction.js)

`transaction transaction.attempt transaction.middleware transaction.run transaction.try`

**lua** [transaction.lua](../../stdlib/lua/hull/web/middleware/transaction.lua)

`middleware run try`

[Types](../../types/hull/modules/web.middleware.transaction.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_mysql.sh`, `tests/e2e_postgres.sh`.

## hull/web/pagination@1 · L894

Flags 0. Dependencies none.

**js** [pagination.js](../../stdlib/js/hull/web/pagination.js)

`pagination pagination.fromQuery pagination.render`

**lua** [pagination.lua](../../stdlib/lua/hull/web/pagination.lua)

`from_query render`

[Types](../../types/hull/modules/web.pagination.d.ts) · See binding, library or dependencies.

Test leads `tests/hull/runtime/js/test_js.c`, `stdlib/lua/hull/tests/test_htmx_pagination.lua`.

## hull/web/pwned@1 · L906

Flags HTTP_CLIENT | HOSTS. Dependencies http-client log crypto time.

**js** [pwned.js](../../stdlib/js/hull/web/pwned.js)

`pwned pwned.check pwned.health`

**lua** [pwned.lua](../../stdlib/lua/hull/web/pwned.lua)

`check health`

[Types](../../types/hull/modules/web.pwned.d.ts) · See binding, library or dependencies.

Test leads `tests/e2e_refusal_codes.sh`, `stdlib/js/hull/tests/test_stdlib_audit17.js`, `stdlib/js/hull/tests/test_stdlib_audit23.js`, `stdlib/js/hull/tests/test_stdlib_audit44.js`, `stdlib/js/hull/tests/test_stdlib_audit50.js`.

## hull/web/sse@1 · L918

Flags HTTP_SERVER. Dependencies none.

**js** [mod_sse.c](../../src/hull/runtime/js/mod_sse.c) [mod_app.c](../../src/hull/runtime/js/mod_app.c) [sse.c](../../src/hull/runtime/js/sse.c)

`app.sse (source note, direct probe failed)`

**lua** [mod_sse.c](../../src/hull/runtime/lua/mod_sse.c) [mod_app.c](../../src/hull/runtime/lua/mod_app.c) [sse.c](../../src/hull/runtime/lua/sse.c)

`app.sse (source note, direct probe failed)`

[Types](../../types/hull/app.d.ts) · Native candidates [sse_format.c](../../src/hull/cap/sse_format.c)

Test leads `tests/e2e_http_stream.sh`, `tests/hull/runtime/js/test_js.c`.

## hull/web/ws-client@1 · L926

Flags HOSTS | HTTP_SERVER. Dependencies none.

**js** [mod_ws_client.c](../../src/hull/runtime/js/mod_ws_client.c) [ws.c](../../src/hull/runtime/js/ws.c)

`wsClient wsClient.connect`

**lua** [mod_ws_client.c](../../src/hull/runtime/lua/mod_ws_client.c) [ws.c](../../src/hull/runtime/lua/ws.c)

`connect`

[Types](../../types/hull/modules/web.ws-client.d.ts) · Native candidates [ws.c](../../src/hull/cap/ws.c)

Test leads `tests/e2e_js_runs.sh`, `tests/e2e_host_port.sh`, `tests/e2e_host_denied.sh`, `tests/e2e_read_secret.sh`, `tests/e2e_http_timeout.sh`.

## hull/web/ws-server@1 · L936

Flags HTTP_SERVER. Dependencies none.

**js** [mod_ws_server.c](../../src/hull/runtime/js/mod_ws_server.c) [mod_app.c](../../src/hull/runtime/js/mod_app.c) [ws.c](../../src/hull/runtime/js/ws.c)

`wsServer wsServer.broadcast wsServer.connections`

**lua** [mod_ws_server.c](../../src/hull/runtime/lua/mod_ws_server.c) [mod_app.c](../../src/hull/runtime/lua/mod_app.c) [ws.c](../../src/hull/runtime/lua/ws.c)

`broadcast connections`

[Types](../../types/hull/modules/web.ws-server.d.ts) · Native candidates [ws.c](../../src/hull/cap/ws.c)

Test leads `tests/e2e_js_runs.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.

## hull/worker@1 · L941

Flags 0. Dependencies none.

**js** [mod_worker.c](../../src/hull/runtime/js/mod_worker.c) [worker.c](../../src/hull/runtime/js/worker.c) [plain_value.c](../../src/hull/runtime/js/plain_value.c)

`worker worker.dispatch`

**lua** [mod_worker.c](../../src/hull/runtime/lua/mod_worker.c) [worker.c](../../src/hull/runtime/lua/worker.c) [plain_value.c](../../src/hull/runtime/lua/plain_value.c)

`dispatch`

[Types](../../types/hull/modules/worker.d.ts) · Native candidates [db.c](../../src/hull/cap/db.c) [db_common.c](../../src/hull/cap/db_common.c) [db_duckdb.c](../../src/hull/cap/db_duckdb.c) [db_dynamic.c](../../src/hull/cap/db_dynamic.c) [db_internal.c](../../src/hull/cap/db_internal.c) [db_live_files.c](../../src/hull/cap/db_live_files.c) [db_mysql.c](../../src/hull/cap/db_mysql.c) [db_postgres.c](../../src/hull/cap/db_postgres.c) [db_registry.c](../../src/hull/cap/db_registry.c) [db_select.c](../../src/hull/cap/db_select.c) [db_session_sql.c](../../src/hull/cap/db_session_sql.c) [db_sqlite.c](../../src/hull/cap/db_sqlite.c) [db_transport.c](../../src/hull/cap/db_transport.c) [db_udf.c](../../src/hull/cap/db_udf.c)

Test leads `tests/e2e_js_runs.sh`, `tests/e2e_sandbox.sh`, `tests/hull/runtime/js/test_js.c`, `tests/hull/runtime/lua/test_lua.c`.
