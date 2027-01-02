# mk/tests.mk - unit tests, MSan, fuzzing, and e2e.
#
# The test/verification RULE section: TEST_* vars, the per-suite test_* build
# rules, the msan/fuzz build variants, and the e2e-* phony targets. Extracted
# verbatim from the root Makefile (build modularization), included at the
# original position (after the base object lists + compile rules it depends
# on). TEST_COMMON_DEPS/LIBS are referenced later by the bench targets, which
# sit after this include so they resolve. Debug (a build mode) and self-build/
# reproducibility (dev targets) stay in the root Makefile.

# ── Tests ───────────────────────────────────────────────────────────

# Discover all test sources under tests/hull/
TEST_SRCS := $(shell find $(TESTDIR)/hull -name 'test_*.c')

# Filter test binaries based on RUNTIME selection
ifeq ($(RUNTIME),js)
  TEST_SRCS := $(filter-out %/test_lua.c %/test_lua_tui_poll.c %/test_buildctx.c %/test_plain_value.c,$(TEST_SRCS))
else ifeq ($(RUNTIME),lua)
  TEST_SRCS := $(filter-out %/test_js_tui_poll.c,$(TEST_SRCS))
  # test_js_session + test_js_lexer + test_js_parser (the JS tooling runtime + frontend) need
  # QuickJS, absent in a lua-only build.
  TEST_SRCS := $(filter-out %/test_plain_value.c %/test_js.c %/test_js_session.c %/test_js_lexer.c %/test_js_parser.c %/test_js_conformance.c %/test_js_annotations.c %/test_js_scope.c %/test_js_frontend.c %/test_js_generation.c %/test_js_fuzz_entry.c %/test_js_golden.c %/test_js_typescript.c,$(TEST_SRCS))
endif

# The release / verify helpers' rules (below) exist only with the HTTP client:
# release_io.c is not compiled without it. Discovery has to agree, or
# `make HL_ENABLE_HTTP=0 test` stops at "No rule to make target".
ifeq ($(HL_ENABLE_HTTP_CLIENT),0)
  TEST_SRCS := $(filter-out %/test_release_io.c %/test_verify_self.c %/test_platform_sig.c,$(TEST_SRCS))
endif

# The same for the subsystems a build without them does not compile: the
# outbound HTTP client and SMTP, the inbound server (body reader, static
# files, WebSocket registry), and - with no TLS / Keel linked at all
# (HL_LINK_TLS=0, i.e. pure-compute) - the TLS client, the mbedTLS crypto
# backend, the CA trust resolver and the Keel-backed network transports.
ifeq ($(HL_ENABLE_HTTP_CLIENT),0)
  TEST_SRCS := $(filter-out %/test_http.c,$(TEST_SRCS))
  TEST_SRCS := $(foreach f,$(TEST_SRCS),$(if $(findstring /test_smtp,$(f)),,$(f)))
endif
ifeq ($(HL_ENABLE_HTTP_SERVER),0)
  TEST_SRCS := $(filter-out %/test_body.c %/test_static.c %/test_ws.c \
      %/test_res_stream.c %/test_sse_format.c,$(TEST_SRCS))
endif
ifeq ($(HL_LINK_TLS),0)
  TEST_SRCS := $(filter-out %/test_tls_client.c %/test_tls_mbedtls_multi_ctx.c \
      %/test_asym.c %/test_ca_trust.c %/test_net_resolve.c %/test_net_stream.c \
      %/test_net_stream_race.c %/test_ssh.c %/test_agent_probe.c,$(TEST_SRCS))
endif
# cap/net_stream.c and cap/ssh.c go whenever both HTTP halves are off, even
# with TLS linked for a network DB (the Makefile's CAP_SRCS filter).
ifeq ($(HL_ENABLE_HTTP_CLIENT)$(HL_ENABLE_HTTP_SERVER),00)
  TEST_SRCS := $(filter-out %/test_net_stream.c %/test_net_stream_race.c %/test_ssh.c,$(TEST_SRCS))
endif

# async/keel.c is not in these builds (the Makefile's ASYNC_BACKEND_SRCS).
ifneq ($(filter 1,$(if $(filter 0,$(HL_ENABLE_HTTP_ANY)),1,) $(HL_KEEL_FEATURE)),)
  TEST_SRCS := $(filter-out %/test_async_keel_oom.c,$(TEST_SRCS))
endif

# Drop DB-dependent tests in pure-compute builds.
# test_js.c and test_lua.c exercise the full orchestration surface
# (including db.*) - they reference hl_db_backend_sqlite directly.
# Pure-compute builds skip them; the runtime sandbox is still covered
# by the smaller runtime-isolated tests.
ifeq ($(HL_ENABLE_DB),0)
  TEST_SRCS := $(filter-out \
      %/test_db.c %/test_db_backend.c %/test_db_select.c %/test_db_dynamic.c \
      %/test_worker_db_tls.c \
      %/test_js.c %/test_lua.c, \
      $(TEST_SRCS))
endif

# The migration runner test opens SQLite (test_migrate.c, audit 25).
ifneq ($(HL_ENABLE_SQLITE),1)
  TEST_SRCS := $(filter-out %/test_migrate.c,$(TEST_SRCS))
endif

# Drop the image codec test when the image subsystem is compiled out; it
# exercises hl_cap_image_* / stb directly and would fail to link.
ifeq ($(HL_ENABLE_IMAGE),0)
  TEST_SRCS := $(filter-out %/test_image.c,$(TEST_SRCS))
endif

# The transport tests direct-compile the SHARED cap/db_transport.c (the extracted
# byte transport backing both wire clients; docs/db_transport_extraction.md),
# which inherently needs KlConnectOp + KlEventCtx - none of which exist on a base
# build. cap/db_transport.c is filtered out of CAP_OBJS unless HL_ENABLE_POSTGRES
# OR HL_ENABLE_MYSQL is set. Gate the PG seam suite on HL_ENABLE_POSTGRES=1; the
# explicit rule below wires it.
ifneq ($(HL_ENABLE_POSTGRES),1)
  TEST_SRCS := $(filter-out %/test_pg_transport.c,$(TEST_SRCS))
endif

# The MySQL seam suite drives the SAME shared cap/db_transport.c through the MySQL
# tag; gate its discovery on HL_ENABLE_MYSQL=1 (the transport cannot avoid Keel).
ifneq ($(HL_ENABLE_MYSQL),1)
  TEST_SRCS := $(filter-out %/test_mysql_transport.c,$(TEST_SRCS))
endif

# test_pg_conn drives hl_pg_conn_start through the shared HlDbTransport byte
# transport (adopt path), so like test_pg_transport it needs KlConnectOp +
# KlEventCtx + cap/db_transport.c, absent on a base (non-Postgres) build. Gate its
# discovery on HL_ENABLE_POSTGRES=1; the explicit rule below wires it.
ifneq ($(HL_ENABLE_POSTGRES),1)
  TEST_SRCS := $(filter-out %/test_pg_conn.c,$(TEST_SRCS))
endif

# test_mysql_conn drives hl_my_conn_start through the shared HlDbTransport byte
# transport (adopt path), so like test_mysql_transport it needs KlConnectOp +
# KlEventCtx + cap/db_transport.c, absent on a base (non-MySQL) build. Gate its
# discovery on HL_ENABLE_MYSQL=1; the explicit rule below wires it.
ifneq ($(HL_ENABLE_MYSQL),1)
  TEST_SRCS := $(filter-out %/test_mysql_conn.c,$(TEST_SRCS))
endif

# test_valkey_conn / test_valkey_backend drive the connection layer, which now
# rides the shared cap/db_transport.c (Keel v3) - absent on a base (non-Valkey)
# build. Gate their discovery on HL_ENABLE_VALKEY=1 (they run under the valkey
# sanitizer CI job); test_valkey_dsn + test_respwire stay Keel-free + ungated.
ifneq ($(HL_ENABLE_VALKEY),1)
  TEST_SRCS := $(filter-out %/test_valkey_conn.c %/test_valkey_backend.c,$(TEST_SRCS))
endif

# Under MSan, drop test_js_conformance. Its oracle calls raw JS_Eval on arbitrary JS
# snippets (including destructuring) to get a ground-truth verdict, which trips a
# use-of-uninitialized-value INSIDE vendored quickjs.c's js_parse_destructuring_element --
# a QuickJS parser-internal quirk (the value is a QuickJS local, never returned to Hull, so
# it does not escape into Hull code). QuickJS IS MSan-instrumented (see the QJS_CFLAGS block
# below), so this is a real read in the vendored interpreter, not a shadow gap. The Hull
# tooling-session path (precompiled bytecode, no runtime parse) stays fully MSan-covered via
# test_js_session / _frontend / _scope / _annotations. Mirrors the project's UBSan-dropped
# stance for vendored interpreters (see the MSAN comment below). MSAN is set on the make
# command line (msan target), so it is defined here during TEST_SRCS filtering.
ifdef MSAN
  TEST_SRCS := $(filter-out %/test_js_conformance.c,$(TEST_SRCS))
endif

# Flatten test paths to build/ binaries: tests/hull/cap/test_body.c → build/test_body
TEST_BINS := $(addprefix $(BUILDDIR)/,$(notdir $(basename $(TEST_SRCS))))

# Test objects need hull capability sources but NOT main.o or runtime objects.
# cap/gpu_helper.c is the one exception: the tests link a copy built with
# -DHL_GPU_HELPER_TEST_HOOKS (the HULL_TEST_GPU_HELPER hooks the helper tests
# drive), so the hull binary and the platform library keep a build without
# them (audit convergence §7.3).
GPU_HELPER_TH_OBJ := $(BUILDDIR)/cap_gpu_helper_th.o
# shared/host.c likewise: the tests link host_th.o, built with
# -DHL_HOST_TEST_HOOKS (hl_host_test_force_windows, so the Windows-only path
# checks run on every CI host - audit 44).
HOST_TH_OBJ := $(BUILDDIR)/host_th.o
# cap/gpu.c likewise: the tests link cap_gpu_th.o, built with
# -DHL_GPU_TEST_HOOKS (hl_gpu_test_set_async_race_hook, so the
# gpu.async.compile settle / abandon race is interleaved - audit 49).
GPU_TH_OBJ := $(BUILDDIR)/cap_gpu_th.o
# shared/stdin_secret.c likewise: the tests link stdin_secret_th.o, built with
# -DHL_STDIN_SECRET_TEST_HOOKS (hl_stdin_secret_test_set_hook, so a signal is
# raised where read_secret's last check has run - audit 51).
STDIN_SECRET_TH_OBJ := $(BUILDDIR)/stdin_secret_th.o
TEST_CAP_OBJS := $(filter-out $(BUILDDIR)/cap_gpu_helper.o $(BUILDDIR)/cap_gpu.o $(HOST_OBJ) $(STDIN_SECRET_OBJ),$(CAP_OBJS)) $(GPU_HELPER_TH_OBJ) $(GPU_TH_OBJ) $(HOST_TH_OBJ) $(STDIN_SECRET_TH_OBJ)
# cap/db_duckdb.c likewise (DuckDB builds only): the tests link
# cap_db_duckdb_th.o, built with -DHL_DUCKDB_TEST_HOOKS
# (hl_db_duckdb_test_set_abandon_ceiling_ms, so the abandoned-statement exit
# ceiling is tested in seconds, not a minute).
ifeq ($(HL_ENABLE_DUCKDB),1)
DUCKDB_TH_OBJ := $(BUILDDIR)/cap_db_duckdb_th.o
TEST_CAP_OBJS := $(filter-out $(BUILDDIR)/cap_db_duckdb.o,$(TEST_CAP_OBJS)) $(DUCKDB_TH_OBJ)
$(DUCKDB_TH_OBJ): $(SRCDIR)/hull/cap/db_duckdb.c | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_DUCKDB_TEST_HOOKS $(INCLUDES) -c -o $@ $<
endif
$(GPU_HELPER_TH_OBJ): $(SRCDIR)/hull/cap/gpu_helper.c | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_GPU_HELPER_TEST_HOOKS $(INCLUDES) -c -o $@ $<
$(GPU_TH_OBJ): $(SRCDIR)/hull/cap/gpu.c $(INCDIR)/hull/cap/gpu.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_GPU_TEST_HOOKS $(INCLUDES) -c -o $@ $<
$(HOST_TH_OBJ): $(SRCDIR)/hull/shared/host.c $(INCDIR)/hull/shared/host.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_HOST_TEST_HOOKS $(INCLUDES) -c -o $@ $<
$(STDIN_SECRET_TH_OBJ): $(SRCDIR)/hull/shared/stdin_secret.c $(INCDIR)/hull/shared/stdin_secret.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_STDIN_SECRET_TEST_HOOKS $(INCLUDES) -c -o $@ $<

# `hull doctor --fix` calls hl_cmd_tools (commands/tools.c) to run the
# ordinary `hull tools install` path.  The base filters that source out of
# CMD_SRCS when HL_ENABLE_HTTP_CLIENT=0 and doctor.c guards the call with
# the same #ifdef, so mirror the gate here rather than linking an object
# that does not exist in a client-less build.
ifeq ($(HL_ENABLE_HTTP_CLIENT),0)
  CMD_TOOLS_OBJ :=
else
  CMD_TOOLS_OBJ := $(BUILDDIR)/cmd_tools.o
endif

# Shared link deps for all tests. RUNTIME_FACTORY_NONE_OBJ supplies the explicit
# empty hl_runtime_feature_factories() default: the base ships no weak default, so
# test binaries (which init runtimes directly, not via the hook) provide the empty
# here. No test links a real runtime-factory registry, so there is no conflict.
TEST_COMMON_DEPS := $(TEST_CAP_OBJS) $(RUNTIME_FACTORY_NONE_OBJ) $(ALLOC_OBJ) $(ASYNC_OBJ) $(ASYNC_BACKEND_OBJS) $(NET_BACKEND_OBJS) $(COMPRESS_OBJ) $(MINIZ_OBJ) $(WORKER_DB_OBJ) $(WORKER_WASM_OBJ) $(WORKER_GPU_OBJ) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(CACERT_OBJ) $(CA_TRUST_OBJ) $(TLS_CLIENT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(SH_SEAL_ARENA_OBJ) $(TOOLS_INSTALL_OBJ) $(PLATFORM_SIG_OBJ) $(WAMR_OBJS) $(MBEDTLS_OBJS) $(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(STB_OBJ) $(KEEL_LIB)
# SH_SEAL_ARENA_OBJ comes BEFORE $(KEEL_LIB) so Hull's instrumented
# copy resolves sh_seal_arena_* symbols first; Keel's copy stays in
# libkeel.a but the linker doesn't pull it (its symbols are already
# satisfied).  Required for MSan instrumentation visibility.
# REGRESSION_STUBS: empty except under scripts/check_regression_test.sh's
# headers-kept pass, which links the PR's tests/regression_stubs/*.c (pre-fix
# stand-ins for a fix's new API) into the test binary it rebuilds.
REGRESSION_STUBS ?=
TEST_COMMON_LIBS := $(REGRESSION_STUBS) $(TEST_CAP_OBJS) $(RUNTIME_FACTORY_NONE_OBJ) $(ALLOC_OBJ) $(ASYNC_OBJ) $(ASYNC_BACKEND_OBJS) $(NET_BACKEND_OBJS) $(COMPRESS_OBJ) $(MINIZ_OBJ) $(WORKER_DB_OBJ) $(WORKER_WASM_OBJ) $(WORKER_GPU_OBJ) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(CACERT_OBJ) $(CA_TRUST_OBJ) $(TLS_CLIENT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(SH_SEAL_ARENA_OBJ) $(WAMR_OBJS) $(MBEDTLS_OBJS) $(KEEL_LIB) $(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(STB_OBJ) $(WGPU_LIB) $(WGPU_FRAMEWORKS) $(DUCKDB_LIBS) -lm -lpthread
# forkpty(3) is in libutil on glibc/musl Linux (used by
# tests/hull/cap/test_tui_lifecycle.c). macOS / BSD ship it inside
# libSystem so no extra flag is needed. Cosmopolitan does not provide
# libutil at all - gating on !COSMO keeps the cosmocc CI green; the
# TUI lifecycle test on cosmo already short-circuits via the
# HL_HAVE_FORKPTY=0 path.
ifeq ($(UNAME_S),Linux)
ifndef COSMO
  TEST_COMMON_LIBS += -lutil
endif
endif

# pgwire codec test: links the codec source directly. cap/pgwire.c is a
# self-contained parser gated out of CAP_OBJS until HL_ENABLE_POSTGRES, so
# the generic cap-test rule below (which relies on TEST_COMMON_LIBS) cannot
# resolve its symbols. Explicit rule wins over the pattern rule.
$(BUILDDIR)/test_pgwire: $(TESTDIR)/hull/cap/test_pgwire.c $(SRCDIR)/hull/cap/pgwire.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/cap/test_pgwire.c $(SRCDIR)/hull/cap/pgwire.c $(LDFLAGS)

# pgwire crypto objects, still used by the mysql tests below.
PG_CRYPTO_OBJS := $(BUILDDIR)/cap_crypto.o $(BUILDDIR)/cap_crypto_hmac_mbedtls.o \
                  $(BUILDDIR)/cap_crypto_asym_mbedtls.o $(BUILDDIR)/cap_crypto_aead_mbedtls.o \
                  $(MBEDTLS_OBJS) $(TWEETNACL_OBJ) $(BCRYPT_OBJS)

# pgwire connection / DSN / handshake test. hl_pg_conn_start rides the shared
# HlDbTransport byte transport (Keel v3; docs/db_transport_extraction.md), so the test source-compiles pg_conn.c +
# pgwire.c + db_transport.c together and links TEST_COMMON_LIBS (which already
# carries Keel, mbedTLS, tls_client, and the crypto SCRAM depends on), mirroring
# test_pg_transport's direct-compile-plus-filter pattern. The three cap objects
# are filtered OUT of the common link so the direct-included definitions do not
# collide. -DHL_PG_NO_TLS is DROPPED (the connection layer + transport are now
# linked) and HL_PG_NO_SCRAM stays off (the test exercises SCRAM). Only reached
# under HL_ENABLE_POSTGRES=1. The socketpair handshake tests stay plaintext (the
# adopt path drives the descriptor directly), so no TLS server is needed.
PG_CONN_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_pg_conn.o $(BUILDDIR)/cap_pgwire.o $(BUILDDIR)/cap_db_transport.o $(BUILDDIR)/cap_db_postgres.o,$(TEST_COMMON_LIBS))
PG_CONN_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_pg_conn.o $(BUILDDIR)/cap_pgwire.o $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_pg_conn: $(TESTDIR)/hull/cap/test_pg_conn.c \
    $(SRCDIR)/hull/cap/pg_conn.c $(SRCDIR)/hull/cap/pgwire.c $(SRCDIR)/hull/cap/db_transport.c \
    $(SRCDIR)/hull/cap/db_postgres.c $(PG_CONN_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/cap/test_pg_conn.c $(SRCDIR)/hull/cap/pg_conn.c $(SRCDIR)/hull/cap/pgwire.c \
		$(SRCDIR)/hull/cap/db_transport.c $(PG_CONN_TEST_LIBS) $(LDFLAGS)

# PostgreSQL-over-Keel transport test: direct-includes src/hull/cap/db_transport.c
# (to unit-test its static helpers: the resolve adapter, the connect machinery,
# the blocking send/recv path) under -DHL_DB_TRANSPORT_TEST_HOOKS, which compiles in the
# gated provider / resolve / pump-checkpoint test seam
# (db_transport_test_socket_provider / db_transport_test_resolve / db_transport_test_checkpoint). The seam is set ONLY on this compile
# line, so the production object never sees it (nm-verified). cap_db_transport.o
# must be EXCLUDED from the common link, else the direct-included definitions
# collide (mirrors test_smtp_transport). Everything else (Keel, mbedTLS, the
# tls_client, the rest of the cap layer) comes from TEST_COMMON_LIBS. Only reached
# under HL_ENABLE_POSTGRES=1 (Keel + cap_db_transport.o present).
PG_TP_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_LIBS))
PG_TP_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_pg_transport: $(TESTDIR)/hull/cap/test_pg_transport.c \
    $(SRCDIR)/hull/cap/db_transport.c $(PG_TP_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_DB_TRANSPORT_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(PG_TP_TEST_LIBS) $(LDFLAGS)

# MySQL seam of the shared-transport test: mirrors test_pg_transport. Direct-compiles
# the independent cap/db_transport.c under -DHL_DB_TRANSPORT_TEST_HOOKS (the gated provider
# / resolve / pump-checkpoint / force-alloc-fail seam, absent from production), and
# excludes cap_db_transport.o from the common link so the direct-included defs do
# not collide. Only reached under HL_ENABLE_MYSQL=1.
MY_TP_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_LIBS))
MY_TP_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_mysql_transport: $(TESTDIR)/hull/cap/test_mysql_transport.c \
    $(SRCDIR)/hull/cap/db_transport.c $(MY_TP_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_DB_TRANSPORT_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(MY_TP_TEST_LIBS) $(LDFLAGS)

# Valkey/Redis RESP2/3 codec test: respwire.c is a self-contained parser gated
# out of CAP_OBJS until HL_ENABLE_VALKEY, so link it directly (explicit rule
# wins over the generic pattern rule).
$(BUILDDIR)/test_respwire: $(TESTDIR)/hull/cap/test_respwire.c $(SRCDIR)/hull/cap/respwire.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/cap/test_respwire.c $(SRCDIR)/hull/cap/respwire.c $(LDFLAGS)

# Valkey/Redis DSN parser test: valkey_conn.c's DSN part is self-contained (no
# socket/TLS yet) and gated out of CAP_OBJS until HL_ENABLE_VALKEY.
# -DHL_VALKEY_NO_TLS keeps the TLS transport out so the DSN test
# needs no Keel/mbedTLS link, mirroring test_pg_conn's -DHL_PG_NO_TLS.
# valkey_conn.c uses the pluggable allocator ($(ALLOC_OBJ)) + sh_arena
# ($(SH_ARENA_OBJ)) for the connection buffer + reply arena.
$(BUILDDIR)/test_valkey_dsn: $(TESTDIR)/hull/cap/test_valkey_dsn.c $(SRCDIR)/hull/cap/valkey_conn.c $(SRCDIR)/hull/cap/respwire.c $(ALLOC_OBJ) $(SH_ARENA_OBJ) $(HEX_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_VALKEY_NO_TLS $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/cap/test_valkey_dsn.c $(SRCDIR)/hull/cap/valkey_conn.c $(SRCDIR)/hull/cap/respwire.c \
		$(ALLOC_OBJ) $(SH_ARENA_OBJ) $(HEX_OBJ) $(LDFLAGS)

# Valkey/Redis connection: HELLO/AUTH handshake + RESP2 fallback + SELECT + a
# command round-trip over a socketpair. Since the connection layer now rides the
# shared cap/db_transport.c (Keel v3), -DHL_VALKEY_NO_TLS is DROPPED and the test
# direct-compiles valkey_conn.c + respwire.c + db_transport.c and links
# TEST_COMMON_LIBS (Keel, mbedTLS, tls_client, crypto), filtering the three direct
# cap objects out of the common link - mirroring test_mysql_conn exactly. The
# socketpair adopt path drives the descriptor directly, so it stays plaintext.
# Only reached under HL_ENABLE_VALKEY=1.
VK_CONN_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_valkey_conn.o $(BUILDDIR)/cap_respwire.o $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_LIBS))
VK_CONN_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_valkey_conn.o $(BUILDDIR)/cap_respwire.o $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_valkey_conn: $(TESTDIR)/hull/cap/test_valkey_conn.c \
    $(SRCDIR)/hull/cap/valkey_conn.c $(SRCDIR)/hull/cap/respwire.c $(SRCDIR)/hull/cap/db_transport.c \
    $(VK_CONN_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/cap/test_valkey_conn.c $(SRCDIR)/hull/cap/valkey_conn.c \
		$(SRCDIR)/hull/cap/respwire.c $(SRCDIR)/hull/cap/db_transport.c $(VK_CONN_TEST_LIBS) $(LDFLAGS)

# Valkey/Redis HlKvBackend op->RESP mapping over a socketpair (valkey.c +
# valkey_conn.c + respwire.c + db_transport.c). Same drop-NO_TLS + direct-compile
# + TEST_COMMON_LIBS treatment as test_valkey_conn, plus valkey.c (the vtable).
VK_BE_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_valkey.o $(BUILDDIR)/cap_valkey_conn.o $(BUILDDIR)/cap_respwire.o $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_LIBS))
VK_BE_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_valkey.o $(BUILDDIR)/cap_valkey_conn.o $(BUILDDIR)/cap_respwire.o $(BUILDDIR)/cap_db_transport.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_valkey_backend: $(TESTDIR)/hull/cap/test_valkey_backend.c \
    $(SRCDIR)/hull/cap/valkey.c $(SRCDIR)/hull/cap/valkey_conn.c $(SRCDIR)/hull/cap/respwire.c $(SRCDIR)/hull/cap/db_transport.c \
    $(VK_BE_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/cap/test_valkey_backend.c $(SRCDIR)/hull/cap/valkey.c \
		$(SRCDIR)/hull/cap/valkey_conn.c $(SRCDIR)/hull/cap/respwire.c $(SRCDIR)/hull/cap/db_transport.c $(VK_BE_TEST_LIBS) $(LDFLAGS)

# Shared TLS-client handshake fd-mode helpers (docs/valkey_keel_transport_slice5.md):
# white-box direct-include of shared/tls_client.c to unit-test tls_fd_set_nonblocking
# / tls_fd_restore (success restoration + both fail-closed paths). TLS_CLIENT_OBJ is
# filtered out of the common link so the direct-included definitions don't collide;
# mbedTLS/keel stay for the symbols the rest of tls_client.c references. Ungated
# (tls_client is always in the base), runs in the default `make test`.
TLS_CLIENT_TEST_LIBS := $(filter-out $(TLS_CLIENT_OBJ),$(TEST_COMMON_LIBS))
TLS_CLIENT_TEST_DEPS := $(filter-out $(TLS_CLIENT_OBJ),$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_tls_client: $(TESTDIR)/hull/test_tls_client.c \
    $(SRCDIR)/hull/shared/tls_client.c $(TLS_CLIENT_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_TLS_CLIENT_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/test_tls_client.c $(TLS_CLIENT_TEST_LIBS) $(LDFLAGS)

# agent TCP-connect liveness probe (`hull agent status`): white-box direct-include
# of agent/probe.c under -DHL_AGENT_PROBE_TEST_HOOKS to drive immediate-success /
# refusal / pending-timeout / pending-succeed / close-once through a fake
# socketpair provider (the private KlEventCtx watches real fds). probe.c is NOT in
# TEST_COMMON_LIBS (no agent_*.o there), so no symbol filter is needed; keel + libc
# supply the rest. Not under tests/hull/cap/, so the generic pattern rule misses it
# - this explicit rule builds it; it still runs in the default `make test`.
$(BUILDDIR)/test_agent_probe: $(TESTDIR)/hull/agent/test_agent_probe.c \
    $(SRCDIR)/hull/agent/probe.c $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_AGENT_PROBE_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/agent/test_agent_probe.c $(TEST_COMMON_LIBS) $(LDFLAGS)

# MySQL/MariaDB codec + DSN test: mysqlwire.c + mysql_conn.c are
# self-contained (no socket/TLS/crypto yet) and gated out of CAP_OBJS until
# HL_ENABLE_MYSQL, so link them directly. Explicit rule wins over the pattern.
# mysql_conn.c has the native_password scramble (cap/crypto -> SHA1), so link
# the crypto objects (reusing the PG set: cap_crypto + mbedTLS + tweetnacl).
# -DHL_MY_NO_TLS keeps mysql_conn.c free of Keel's KlTls (raw-socket transport)
# so the codec test needs no TLS link, mirroring test_pg_conn's -DHL_PG_NO_TLS.
$(BUILDDIR)/test_mysqlwire: $(TESTDIR)/hull/cap/test_mysqlwire.c $(SRCDIR)/hull/cap/mysqlwire.c $(SRCDIR)/hull/cap/mysql_conn.c $(PG_CRYPTO_OBJS) $(HEX_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_MY_NO_TLS $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/cap/test_mysqlwire.c $(SRCDIR)/hull/cap/mysqlwire.c \
		$(SRCDIR)/hull/cap/mysql_conn.c $(PG_CRYPTO_OBJS) $(HEX_OBJ) $(LDFLAGS)

# mysql connection / handshake test. hl_my_conn_start rides the shared HlDbTransport
# byte transport (Keel v3), so the test source-compiles mysql_conn.c + mysqlwire.c
# + db_transport.c together and links TEST_COMMON_LIBS (which already carries
# Keel, mbedTLS, tls_client, and the crypto the auth scrambles depend on),
# mirroring test_pg_conn's direct-compile-plus-filter pattern. The three cap
# objects are filtered OUT of the common link so the direct-included definitions
# do not collide. -DHL_MY_NO_TLS is DROPPED (the connection layer + transport are
# now linked). Only reached under HL_ENABLE_MYSQL=1. The socketpair handshake
# tests stay plaintext (the adopt path drives the descriptor directly), so no TLS
# server is needed. The test also #includes cap/db_mysql.c (the backend's static
# transaction bookkeeping), so cap_db_mysql.o is filtered out too.
MY_CONN_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_mysql_conn.o $(BUILDDIR)/cap_mysqlwire.o $(BUILDDIR)/cap_db_transport.o $(BUILDDIR)/cap_db_mysql.o,$(TEST_COMMON_LIBS))
MY_CONN_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_mysql_conn.o $(BUILDDIR)/cap_mysqlwire.o $(BUILDDIR)/cap_db_transport.o $(BUILDDIR)/cap_db_mysql.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_mysql_conn: $(TESTDIR)/hull/cap/test_mysql_conn.c \
    $(SRCDIR)/hull/cap/mysql_conn.c $(SRCDIR)/hull/cap/mysqlwire.c $(SRCDIR)/hull/cap/db_transport.c \
    $(SRCDIR)/hull/cap/db_mysql.c $(MY_CONN_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/cap/test_mysql_conn.c $(SRCDIR)/hull/cap/mysql_conn.c $(SRCDIR)/hull/cap/mysqlwire.c \
		$(SRCDIR)/hull/cap/db_transport.c $(MY_CONN_TEST_LIBS) $(LDFLAGS)

# SMTP transport test: includes src/hull/cap/smtp.c + smtp_transport.c DIRECTLY
# (to unit-test their static helpers: the incremental reply parser, the AUTH
# scrub, the chunked write path). So cap_smtp.o + cap_smtp_transport.o must be
# EXCLUDED from the common link, else the direct-included definitions collide
# (mirrors test_pg_conn's direct-source pattern). Everything else (Keel, mbedTLS,
# the rest of the cap layer) comes from TEST_COMMON_LIBS. The two sources are
# prerequisites so a change to either rebuilds the test.
SMTP_TP_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_smtp.o $(BUILDDIR)/cap_smtp_transport.o,$(TEST_COMMON_LIBS))
SMTP_TP_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_smtp.o $(BUILDDIR)/cap_smtp_transport.o,$(TEST_COMMON_DEPS))
# -DHL_SMTP_TEST_HOOKS compiles in the gated AUTH-scrub test seam in smtp.c
# (the smtp_test_auth_send / smtp_test_auth_probe function pointers). It is set
# ONLY here, on this test's compile line, so the normal build never sees it and
# the seam is absent + zero-overhead in the shipped binary.
$(BUILDDIR)/test_smtp_transport: $(TESTDIR)/hull/cap/test_smtp_transport.c \
    $(SRCDIR)/hull/cap/smtp.c $(SRCDIR)/hull/cap/smtp_transport.c $(SMTP_TP_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_SMTP_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SMTP_TP_TEST_LIBS) $(LDFLAGS)

# Net stream connect-race test: defines its own hl_net_resolve (a blackhole
# address first, loopback second) so a Happy-Eyeballs race is deterministic, so
# cap_net_resolve.o is EXCLUDED from this test's link (audit 33).
NET_RACE_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_net_resolve.o,$(TEST_COMMON_LIBS))
NET_RACE_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_net_resolve.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_net_stream_race: $(TESTDIR)/hull/cap/test_net_stream_race.c \
    $(NET_RACE_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(NET_RACE_TEST_LIBS) $(LDFLAGS)

# SMTP op test: direct-includes src/hull/cap/smtp_op.c under -DHL_SMTP_TEST_HOOKS
# to drive its allocation seam (the deterministic fail-after-N sweep + scrub
# interposer). cap_smtp_op.o is EXCLUDED from this test's link so the
# direct-included definitions do not collide (mirrors test_smtp_transport).
SMTP_OP_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_smtp_op.o,$(TEST_COMMON_LIBS))
SMTP_OP_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_smtp_op.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_smtp_op: $(TESTDIR)/hull/cap/test_smtp_op.c \
    $(SRCDIR)/hull/cap/smtp_op.c $(SMTP_OP_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_SMTP_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SMTP_OP_TEST_LIBS) $(LDFLAGS)

# SMTP worker-op ownership core: direct-includes src/hull/cap/smtp_worker.c under
# -DHL_SMTP_TEST_HOOKS to drive the free-observer seam + the injectable execute.
# cap_smtp_worker.o is excluded from this test's link (direct-included). It still
# links cap_smtp_op.o for hl_smtp_op_* used to build inputs.
SMTP_WORKER_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_smtp_worker.o,$(TEST_COMMON_LIBS))
SMTP_WORKER_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_smtp_worker.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_smtp_worker: $(TESTDIR)/hull/cap/test_smtp_worker.c \
    $(SRCDIR)/hull/cap/smtp_worker.c $(SMTP_WORKER_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_SMTP_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SMTP_WORKER_TEST_LIBS) $(LDFLAGS)

# SMTP submit/ordering layer: direct-includes src/hull/cap/smtp_submit.c AND
# smtp_op.c under -DHL_SMTP_TEST_HOOKS - the former to drive its ctx-alloc seam
# and the injected pool + suspend + resume seams (a fake backend that can hold or
# drop a completed done_fn), the latter to drive the op alloc/free seam and prove
# owned inputs are freed on every path (balanced alloc/free). cap_smtp_submit.o
# AND cap_smtp_op.o are excluded from this test's link (both direct-included); it
# still links cap_smtp_worker.o / cap_smtp_admit.o for the composed primitives.
SMTP_SUBMIT_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_smtp_submit.o $(BUILDDIR)/cap_smtp_op.o,$(TEST_COMMON_LIBS))
SMTP_SUBMIT_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_smtp_submit.o $(BUILDDIR)/cap_smtp_op.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_smtp_submit: $(TESTDIR)/hull/cap/test_smtp_submit.c \
    $(SRCDIR)/hull/cap/smtp_submit.c $(SRCDIR)/hull/cap/smtp_op.c $(SMTP_SUBMIT_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_SMTP_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SMTP_SUBMIT_TEST_LIBS) $(LDFLAGS)

# SMTP async orchestration (two-pass shutdown ownership): direct-includes
# src/hull/cap/smtp_async.c under -DHL_SMTP_TEST_HOOKS for the op-alloc seam + the
# static helpers; cap_smtp_async.o is excluded (direct-included). Links the other
# smtp cap primitives + the base async/net stubs.
SMTP_ASYNC_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_smtp_async.o,$(TEST_COMMON_LIBS))
SMTP_ASYNC_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_smtp_async.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_smtp_async: $(TESTDIR)/hull/cap/test_smtp_async.c \
    $(SRCDIR)/hull/cap/smtp_async.c $(SMTP_ASYNC_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_SMTP_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SMTP_ASYNC_TEST_LIBS) $(LDFLAGS)

# SMTP per-worker TLS-context cache: direct-includes src/hull/cap/smtp_tls.c
# under -DHL_SMTP_TEST_HOOKS to substitute fake ctx create/destroy and exercise
# the cache keying / lazy creation / destruction / failure paths without live
# mbedTLS. cap_smtp_tls.o is excluded from this test's link.
SMTP_TLS_TEST_LIBS := $(filter-out $(BUILDDIR)/cap_smtp_tls.o,$(TEST_COMMON_LIBS))
SMTP_TLS_TEST_DEPS := $(filter-out $(BUILDDIR)/cap_smtp_tls.o,$(TEST_COMMON_DEPS))
$(BUILDDIR)/test_smtp_tls: $(TESTDIR)/hull/cap/test_smtp_tls.c \
    $(SRCDIR)/hull/cap/smtp_tls.c $(SMTP_TLS_TEST_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_SMTP_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SMTP_TLS_TEST_LIBS) $(LDFLAGS)

# TUI cap-layer tests: cap/tui.c + tui_input.c + tui_width.c are filtered out of
# CAP_OBJS on the default (TUI-free) base - they live only in the composable
# feature archive. These tests call hl_cap_tui_* directly, so link the three TUI
# objects explicitly (built TUI-enabled via their target-specific CFLAGS above).
# A static-pattern rule wins over the generic cap-test pattern below. On a
# monolithic HL_ENABLE_TUI=1 build the objects are ALREADY in TEST_COMMON_LIBS
# (via CAP_OBJS), so the extra list is empty there - a doubled object on the
# link line is a multiple-definition error under GNU ld.
ifeq ($(HL_ENABLE_TUI),1)
TUI_CAP_TEST_OBJS :=
else
TUI_CAP_TEST_OBJS := $(BUILDDIR)/cap_tui.o $(BUILDDIR)/cap_tui_input.o $(BUILDDIR)/cap_tui_width.o
endif
$(BUILDDIR)/test_tui_lifecycle $(BUILDDIR)/test_tui_parser $(BUILDDIR)/test_tui_width: \
$(BUILDDIR)/test_%: $(TESTDIR)/hull/cap/test_%.c $(TUI_CAP_TEST_OBJS) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(TUI_CAP_TEST_OBJS) $(TEST_COMMON_LIBS) $(LDFLAGS)

# Capability tests (tests/hull/cap/)
$(BUILDDIR)/test_%: $(TESTDIR)/hull/cap/test_%.c $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(TEST_COMMON_LIBS) $(LDFLAGS)

# BuildContext (tests/hull/buildctx/): the Lua action core, plugin host and
# registration (stdlib/cli/lua/hull/buildctx/) over their native bindings
# (hull.buildctx._fs / _store / _plugin), in a plain Lua state with the cap
# layer linked for the fs policy and the Lua manifest reader for the plugin
# preset. The plugin host leg spawns real plugins: the hull binary, built first.
BUILDCTX_TEST_OBJS := $(BUILDDIR)/lua_rt_mod_buildctx.o $(BUILDDIR)/lua_rt_plain_value.o $(BUILDDIR)/manifest.o $(BUILDDIR)/manifest_lua.o $(SANDBOX_OBJ) $(PLEDGE_OBJS)
$(BUILDDIR)/test_buildctx: $(TESTDIR)/hull/buildctx/test_buildctx.c $(BUILDCTX_TEST_OBJS) $(RUNTIME_CACHE_COMMON_OBJ) $(LUA_OBJS) $(TEST_COMMON_DEPS) | $(BUILDDIR) $(BUILDDIR)/hull
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(BUILDCTX_TEST_OBJS) $(RUNTIME_CACHE_COMMON_OBJ) $(LUA_OBJS) $(TEST_COMMON_LIBS) $(LDFLAGS)

# A helper process on one inherited socket (shared/child_channel.c): frames,
# deadlines, a spawned child on fd 3 with a filtered environment. Linked with
# child_channel_th.o, built with -DHL_CHAN_TEST_HOOKS
# (hl_chan_test_force_close_fallback, so the descriptor-closing fallbacks run
# on a kernel with close_range - audit 50).
CHILD_CHANNEL_TH_OBJ := $(BUILDDIR)/child_channel_th.o
$(CHILD_CHANNEL_TH_OBJ): $(SRCDIR)/hull/shared/child_channel.c $(INCDIR)/hull/shared/child_channel.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_CHAN_TEST_HOOKS $(INCLUDES) -c -o $@ $<
$(BUILDDIR)/test_child_channel: $(TESTDIR)/hull/test_child_channel.c $(CHILD_CHANNEL_TH_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_CHAN_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(CHILD_CHANNEL_TH_OBJ) $(LDFLAGS)

# The plugin side of a build plugin's channel (shared/build_plugin.c): the
# manifest preset and the inherited descriptor.
$(BUILDDIR)/test_build_plugin: $(TESTDIR)/hull/test_build_plugin.c $(BUILD_PLUGIN_OBJ) $(PLAIN_VALUE_OBJ) $(CHILD_CHANNEL_OBJ) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(BUILD_PLUGIN_OBJ) $(PLAIN_VALUE_OBJ) $(CHILD_CHANNEL_OBJ) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) $(LDFLAGS)

# The build plugin channel's value encoding and its Lua / QuickJS walkers:
# the codec, both engines and the two walker objects, nothing else.
$(BUILDDIR)/test_plain_value: $(TESTDIR)/hull/test_plain_value.c $(PLAIN_VALUE_OBJ) $(BUILDDIR)/lua_rt_plain_value.o $(BUILDDIR)/js_plain_value.o $(LUA_OBJS) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(PLAIN_VALUE_OBJ) $(BUILDDIR)/lua_rt_plain_value.o $(BUILDDIR)/js_plain_value.o $(LUA_OBJS) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.source.lua (pure-Lua source-analysis layer): a vanilla lua_State harness
# linking ONLY the vendored Lua 5.4 objects (no Hull sandbox / cap layer). The
# test .c lives under tests/hull/source/, so it is not matched by the cap/ pattern
# rule above -- explicit recipe. It runs the co-located Lua test scripts from the
# repo-root source tree via package.path.
$(BUILDDIR)/test_lua_source: $(TESTDIR)/hull/source/test_lua_source.c $(LUA_OBJS) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/lua -o $@ $< $(LUA_OBJS) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) -lm $(LDFLAGS)

# hull.frontend JS tooling runtime: links the restricted QuickJS tooling session
# + the cli-js registry + vendored QuickJS. Proves the runtime / byte transport / module
# loading / limits / exception-conversion / lifecycle independently of any parser. Lives
# under tests/hull/frontend/, so it needs an explicit recipe (not the cap/ pattern rule).
$(BUILDDIR)/test_js_session: $(TESTDIR)/hull/frontend/test_js_session.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.frontend JS lexer: same tooling-session link, drives hull:source:lexer via
# the embedded hull:source:lextest driver. Explicit recipe (tests/hull/frontend/).
$(BUILDDIR)/test_js_lexer: $(TESTDIR)/hull/frontend/test_js_lexer.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.frontend JS parser: same tooling-session link, drives hull:source:parser via
# the embedded hull:source:parse driver. Explicit recipe (tests/hull/frontend/).
$(BUILDDIR)/test_js_parser: $(TESTDIR)/hull/frontend/test_js_parser.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.frontend JS conformance: runs the corpus through the session parser AND a
# QuickJS compile-only oracle, so it links both the session and QuickJS. Explicit recipe.
$(BUILDDIR)/test_js_conformance: $(TESTDIR)/hull/frontend/test_js_conformance.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) -lm -lpthread $(LDFLAGS)

# hull.frontend JS annotations: drives hull:source:parse and asserts on attached JSDoc
# annotations. Same tooling-session link. Explicit recipe (tests/hull/frontend/).
$(BUILDDIR)/test_js_annotations: $(TESTDIR)/hull/frontend/test_js_annotations.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.frontend JS scope: drives hull:source:resolveScope and asserts on the binding /
# reference model. Same tooling-session link. Explicit recipe (tests/hull/frontend/).
$(BUILDDIR)/test_js_scope: $(TESTDIR)/hull/frontend/test_js_scope.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.frontend JS adapter: drives frontendAnalyze / frontendSemantics / frontendScope
# and asserts on the normalized facts + semantics + handle lifetime. Explicit recipe.
$(BUILDDIR)/test_js_frontend: $(TESTDIR)/hull/frontend/test_js_frontend.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.frontend JS-mode output snapshot: digests the frozen inputs through lex / parse /
# resolveScope and compares with tests/fixtures/js_frontend_golden/golden.txt (the TypeScript
# work must not change JS mode). Regenerate with `make js-frontend-golden`. Explicit recipe.
$(BUILDDIR)/test_js_golden: $(TESTDIR)/hull/frontend/test_js_golden.c $(TESTDIR)/hull/frontend/js_frontend_dump.h $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.frontend TypeScript mode (docs/typescript_design.md section 3): the mode's hook points,
# the lexer's splitGreater and hull:source:ts_erase, plus TS mode == JS mode once its refusals
# are removed, over the golden inputs and the repo's JS. Explicit recipe.
$(BUILDDIR)/test_js_typescript: $(TESTDIR)/hull/frontend/test_js_typescript.c $(TESTDIR)/hull/frontend/js_frontend_dump.h $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# Regression for the libFuzzer test entry hull:source:tests:fuzz_parse recovery classification
# (docs/js_source_fuzz_design.md 4.2). Links the TEST cli-js registry (carries fuzz_parse), the
# session, and QuickJS -- like test_js_generation but without the manager. Drives the entry
# through precompiled bytecode (no raw JS_Eval), so it stays in the MSan run.
$(BUILDDIR)/test_js_fuzz_entry: $(TESTDIR)/hull/frontend/test_js_fuzz_entry.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_TEST_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_TEST_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# hull.frontend JS generation manager: the C-owned session/token manager; links the
# manager + the session + registry + QuickJS. The manager SOURCE is compiled directly here with
# -DHL_JS_GEN_TESTING (not the prebuilt non-testing obj) so the test-only introspection entries
# (hl_js_gen_live_count / hl_js_gen_probe) are present for the ownership + authority proofs.
# Links the TEST cli-js registry (STDLIB_JS_CLI_TEST_REGISTRY_O), which includes the tests/-only
# authority probe module; the production registry (STDLIB_JS_CLI_REGISTRY_O, in the shipped hull)
# does not carry it.
$(BUILDDIR)/test_js_generation: $(TESTDIR)/hull/frontend/test_js_generation.c $(SRCDIR)/hull/frontend/js_generation.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_TEST_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_JS_GEN_TESTING $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $(TESTDIR)/hull/frontend/test_js_generation.c $(SRCDIR)/hull/frontend/js_generation.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_TEST_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

# The CPU the AOT test fixtures are compiled for. Without --cpu, wamrc asks
# LLVM for the host's, and a runner whose CPU the vendored LLVM does not know
# comes back "generic": baseline x86-64, no SSE4.1, which fails wamrc's SIMD
# check ("SIMD compatibility check failed") - so the same commit passed or
# failed by which machine CI drew. x86-64-v2 has SSE4.1/4.2, so the check
# passes everywhere, and pinning it makes the fixtures the same on every
# runner. SIMD stays ON: gsub.wat exercises v128.load on purpose. aarch64's
# generic target already has NEON, so it needs no pin. --target goes with it:
# wamrc refuses a --cpu without one ("target isn't specified for cpu").
WAMRC_TEST_CPU := $(if $(filter x86_64 amd64,$(shell uname -m 2>/dev/null)),--target=x86_64 --cpu=x86-64-v2,)

# Read-only shared-heap C-API test: build-time AOT fixture. Generate an .aot from
# the embedded .wasm via the Hull-built wamrc when present (arch + OS correct);
# otherwise a zero-length stub so the test compiles and SKIPS the AOT case
# (interp + e2e-compute + the WAMR-unit AOT matrix still cover AOT). The test is
# picked up by the generic rule above; here it just gains the generated header on
# its include path + as a prerequisite.
$(BUILDDIR)/gen_ro_heap_aot.h: $(TESTDIR)/hull/fixtures/ro_heap.wasm | $(BUILDDIR)
	@w="$(BUILDDIR)/wamrc"; [ -x "$$w" ] || w="$(BUILDDIR)/wamrc-build/wamrc"; \
	if [ -x "$$w" ] && "$$w" --opt-level=3 $(WAMRC_TEST_CPU) --bounds-checks=1 --enable-shared-heap \
	        -o $(BUILDDIR)/ro_heap.aot $< >/dev/null 2>&1; then \
	    (cd $(BUILDDIR) && xxd -i ro_heap.aot) \
	      | sed -E 's/unsigned char.*\[\]/static const unsigned char ro_heap_aot[]/; s/unsigned int.*_len/static const unsigned int ro_heap_aot_len/' > $@; \
	    echo "  [ro-heap] embedded wamrc-built .aot fixture ($$("$$w" --version 2>/dev/null | head -1))"; \
	else \
	    printf 'static const unsigned char ro_heap_aot[1] = {0};\nstatic const unsigned int ro_heap_aot_len = 0;\n' > $@; \
	    echo "  [ro-heap] wamrc not built; AOT sub-case will skip"; \
	fi
$(BUILDDIR)/test_wasm_readonly_heap: INCLUDES += -I$(BUILDDIR)
$(BUILDDIR)/test_wasm_readonly_heap: $(BUILDDIR)/gen_ro_heap_aot.h

# Guarded-subrange shared-heap test (WAMR patch 0004). A build-generated
# SW-bound (--bounds-checks=1) AOT fixture from the .wasm, so the matrix runs on
# interp + AOT-SW. Skips (empty fixture) when wamrc is absent; the interpreter
# case always runs. HW-bound OOB-to-trap needs the full runtime (e2e-compute);
# the guard is bound-mode-independent, so SW-bound proves it deterministically.
#
# The two failure causes are reported SEPARATELY, and wamrc's own error is kept.
# Folded together as `[ -x w ] && w ...`, an invocation that FAILED was reported
# as "wamrc not built" with its stderr sent to /dev/null - so a CI step could
# print `ci_ensure_wamrc: build/wamrc present and executable` and then
# `[gsub] wamrc not built` two lines later, and the real cause was unrecoverable
# from the log. (That is not hypothetical: ci_ensure_wamrc.sh's own header
# records chasing a disappearing wamrc that was "never reproduced from a clean
# tree" - which is what a message naming the wrong cause produces.)
define GEN_GSUB_AOT
	@w="$(BUILDDIR)/wamrc"; [ -x "$$w" ] || w="$(BUILDDIR)/wamrc-build/wamrc"; \
	if [ ! -x "$$w" ]; then \
	    printf 'static const unsigned char $(3)[1] = {0};\nstatic const unsigned int $(3)_len = 0;\n' > $(1); \
	    echo "  [gsub] no wamrc at $(BUILDDIR)/wamrc or $(BUILDDIR)/wamrc-build/wamrc; $(3) sub-case will skip"; \
	else \
	    rc=0; "$$w" --opt-level=3 $(WAMRC_TEST_CPU) $(2) --enable-shared-heap \
	        -o $(BUILDDIR)/$(3).aot $< >$(BUILDDIR)/$(3).aot.log 2>&1 || rc=$$?; \
	    if [ "$$rc" = 0 ]; then \
	        (cd $(BUILDDIR) && xxd -i $(3).aot) \
	          | sed -E 's/unsigned char.*\[\]/static const unsigned char $(3)[]/; s/unsigned int.*_len/static const unsigned int $(3)_len/' > $(1); \
	        echo "  [gsub] embedded wamrc-built $(3) fixture"; \
	    else \
	        printf 'static const unsigned char $(3)[1] = {0};\nstatic const unsigned int $(3)_len = 0;\n' > $(1); \
	        echo "  [gsub] $$w FAILED on $(3) (exit $$rc); sub-case will skip. Its output:"; \
	        sed 's/^/      /' $(BUILDDIR)/$(3).aot.log; \
	    fi; \
	fi
endef
$(BUILDDIR)/gen_gsub_aot_sw.h: $(TESTDIR)/hull/fixtures/gsub.wasm | $(BUILDDIR)
	$(call GEN_GSUB_AOT,$@,--bounds-checks=1,gsub_aot_sw)
$(BUILDDIR)/test_wasm_guarded_subrange: INCLUDES += -I$(BUILDDIR)
$(BUILDDIR)/test_wasm_guarded_subrange: $(BUILDDIR)/gen_gsub_aot_sw.h

# Mapped-span lifecycle. SW-bound AOT fixture of the same
# store_i32/load_i32 module the test embeds, so the span lifecycle + Design B
# guest-window checks run under AOT too (skipped when wamrc is absent; the
# wasm-readonly-heap-aot CI job builds wamrc and asserts the AOT case is NOT
# skipped).
$(BUILDDIR)/gen_ro_heap_span_aot.h: $(TESTDIR)/hull/fixtures/ro_heap.wasm | $(BUILDDIR)
	$(call GEN_GSUB_AOT,$@,--bounds-checks=1,ro_heap_span_aot)
$(BUILDDIR)/test_wasm_spans: INCLUDES += -I$(BUILDDIR)
$(BUILDDIR)/test_wasm_spans: $(BUILDDIR)/gen_ro_heap_span_aot.h

# Memory64 AOT fixture (#318, D4.3). There is NO --enable-memory64 wamrc flag in the
# vendored WAMR -- wamrc AUTO-DETECTS Memory64 from the module's (memory i64) type
# (its --bounds-checks help even refers to "when memory64 is enabled" as a module
# property). $(3) carries any extra wamrc flags: echo64 passes NONE (it uses no
# shared heap, so shared-heap codegen is just dead weight -- NOT for safety: #336's
# isolation experiment confirmed a heap-less --enable-shared-heap mem64 AOT is safe
# on Hull's 64-bit targets, correcting an earlier #318 mis-attribution); spanread64
# passes --enable-shared-heap (its test DOES attach a span heap, #334). On a wamrc
# FAILURE (present but the compile
# errored) the stderr is surfaced (CI ::warning) before falling back to an empty
# fixture, so the cause is visible rather than silently swallowed.
# $(1)=out header, $(2)=array stem, $(3)=extra wamrc flags.
define GEN_MEM64_AOT
	@w="$(BUILDDIR)/wamrc"; [ -x "$$w" ] || w="$(BUILDDIR)/wamrc-build/wamrc"; \
	if [ -x "$$w" ]; then \
	    if "$$w" --opt-level=3 $(WAMRC_TEST_CPU) --bounds-checks=1 $(3) \
	            -o $(BUILDDIR)/$(2).aot $< 2>$(BUILDDIR)/$(2).wamrc.err; then \
	        (cd $(BUILDDIR) && xxd -i $(2).aot) \
	          | sed -E 's/unsigned char.*\[\]/static const unsigned char $(2)[]/; s/unsigned int.*_len/static const unsigned int $(2)_len/' > $(1); \
	        echo "  [mem64] embedded wamrc-built $(2) fixture"; \
	    else \
	        echo "::warning::wamrc failed to AOT-compile $(2):"; \
	        cat $(BUILDDIR)/$(2).wamrc.err || :; \
	        printf 'static const unsigned char $(2)[1] = {0};\nstatic const unsigned int $(2)_len = 0;\n' > $(1); \
	        echo "  [mem64] wamrc failed; $(2) sub-case will skip"; \
	    fi; \
	else \
	    printf 'static const unsigned char $(2)[1] = {0};\nstatic const unsigned int $(2)_len = 0;\n' > $(1); \
	    echo "  [mem64] wamrc not built; $(2) sub-case will skip"; \
	fi
endef

# echo64.wasm is a (memory i64) module that cannot run under the fast interpreter,
# so wamrc AOT-compiles it (auto-detecting Memory64 from the module). The embedded
# .aot lets test_wasm load echo64 as AOT + Memory64 and exercise the 8-cell
# hull_process dispatch + readback. Skips (empty fixture) when wamrc is absent; the
# wasm-readonly-heap-aot CI job builds wamrc and asserts the case is NOT skipped.
$(BUILDDIR)/gen_echo64_aot.h: $(TESTDIR)/fixtures/compute/echo64.wasm | $(BUILDDIR)
	$(call GEN_MEM64_AOT,$@,echo64_aot,)
$(BUILDDIR)/test_wasm: INCLUDES += -I$(BUILDDIR)
$(BUILDDIR)/test_wasm: $(BUILDDIR)/gen_echo64_aot.h

# spanread64.wasm (#334): a (memory i64) mapped-span reader. AOT-compiled WITH
# --enable-shared-heap (spans ARE a shared heap and ARE attached for the call --
# whether a shared-heap mem64 AOT runs correctly WITH a heap attached is what the
# memory64_span_readback test validates). Skips when wamrc is absent; the
# wasm-readonly-heap-aot CI job asserts the case is NOT skipped.
$(BUILDDIR)/gen_spanread64_aot.h: $(TESTDIR)/fixtures/compute/spanread64.wasm | $(BUILDDIR)
	$(call GEN_MEM64_AOT,$@,spanread64_aot,--enable-shared-heap)
$(BUILDDIR)/test_wasm_spans: $(BUILDDIR)/gen_spanread64_aot.h

# Freestanding-libc fixture (#327). Embed memops.wasm as a C byte array so the
# unit test's bytes never drift from the committed fixture (which build_memops.sh
# rebuilds from the canonical hull_compute.h). No wamrc: interpreter-only here;
# the AOT leg + the real-`hull compute build` objdump import scan are in
# tests/e2e_compute_memops.sh.
$(BUILDDIR)/gen_memops_wasm.h: $(TESTDIR)/fixtures/compute/memops.wasm | $(BUILDDIR)
	@cp $< $(BUILDDIR)/memops.wasm
	@(cd $(BUILDDIR) && xxd -i memops.wasm) \
	  | sed -E 's/unsigned char.*\[\]/static const unsigned char memops_wasm[]/; s/unsigned int.*_len/static const unsigned int memops_wasm_len/' > $@
$(BUILDDIR)/test_wasm_memops: INCLUDES += -I$(BUILDDIR)
$(BUILDDIR)/test_wasm_memops: $(BUILDDIR)/gen_memops_wasm.h

# hull_span.h native-vs-WASM differential (#324 3b). Embed the self-contained
# guest as a byte array (interpreter) + build an AOT fixture from the same .wasm
# when wamrc is present (skips to an empty fixture otherwise; the CI AOT job
# builds wamrc and asserts the AOT diff sub-case is NOT skipped). The test also
# needs templates/ (hull_span.h) and the shared spandiff_ops.h on its include path.
$(BUILDDIR)/gen_spandiff_wasm.h: $(TESTDIR)/fixtures/compute/spandiff.wasm | $(BUILDDIR)
	@cp $< $(BUILDDIR)/spandiff.wasm
	@(cd $(BUILDDIR) && xxd -i spandiff.wasm) \
	  | sed -E 's/unsigned char.*\[\]/static const unsigned char spandiff_wasm[]/; s/unsigned int.*_len/static const unsigned int spandiff_wasm_len/' > $@
$(BUILDDIR)/gen_spandiff_aot.h: $(TESTDIR)/fixtures/compute/spandiff.wasm | $(BUILDDIR)
	$(call GEN_GSUB_AOT,$@,,spandiff_aot)
$(BUILDDIR)/test_span_diff: INCLUDES += -I$(BUILDDIR) -Itemplates -I$(TESTDIR)/fixtures/compute
$(BUILDDIR)/test_span_diff: $(BUILDDIR)/gen_spandiff_wasm.h $(BUILDDIR)/gen_spandiff_aot.h

# Top-level tests (tests/hull/)
$(BUILDDIR)/test_parse_size: $(TESTDIR)/hull/test_parse_size.c $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(TEST_COMMON_LIBS) $(LDFLAGS)

# Pins bcrypt_pbkdf to a published vector by calling the VENDORED symbol
# directly, not the cap wrapper. The objects arrive via TEST_COMMON_LIBS (they
# have to: cap/crypto.c calls the KDF, so every test that links the cap set
# needs them), which is why they are not named again here - doing so is a
# multiple-definition error on ld.bfd.
$(BUILDDIR)/test_bcrypt: $(TESTDIR)/hull/cap/test_bcrypt.c $(BCRYPT_OBJS) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(TEST_COMMON_LIBS) $(LDFLAGS)

# CFI death test - verifies -fsanitize=cfi-icall traps wrong-typed
# indirect calls.  Self-skips on non-CFI builds via __has_feature.
# No deps beyond libc.
$(BUILDDIR)/test_cfi: $(TESTDIR)/hull/test_cfi.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(LDFLAGS)

# CSP preset registry - tiny, no deps beyond <string.h>.
$(BUILDDIR)/test_csp: $(TESTDIR)/hull/test_csp.c $(CSP_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(CSP_OBJ) $(LDFLAGS)

# Header-only: include/hull/runtime_flags.h (the --hull-<name> rewrite).
$(BUILDDIR)/test_runtime_flags: $(TESTDIR)/hull/test_runtime_flags.c $(INCDIR)/hull/runtime_flags.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(LDFLAGS)

# The kernel-grant resolver (hl_sandbox_resolve_grant) in sandbox.c.
$(BUILDDIR)/test_sandbox_grant: $(TESTDIR)/hull/test_sandbox_grant.c $(SANDBOX_OBJ) $(PLEDGE_OBJS) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(SANDBOX_OBJ) $(PLEDGE_OBJS) $(TEST_COMMON_LIBS) $(LDFLAGS)

$(BUILDDIR)/test_hex: $(TESTDIR)/hull/test_hex.c $(HEX_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(HEX_OBJ) $(LDFLAGS)

# The security posture (shared/posture.c, M3): hardened admission on synthetic
# tables, the receipt, and the Linux read-back (seccomp on every thread).
$(BUILDDIR)/test_posture: $(TESTDIR)/hull/test_posture.c $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(TEST_COMMON_LIBS) $(LDFLAGS)

# http.unix_sockets: entry shape, resolution, the dial-time path check and the
# URL rewrite (shared/http_unix.h, #1228). libc-only.
$(BUILDDIR)/test_http_unix: $(TESTDIR)/hull/test_http_unix.c $(HTTP_UNIX_OBJ) $(UNIX_PATH_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(HTTP_UNIX_OBJ) $(UNIX_PATH_OBJ) $(LDFLAGS)

# hull/net/unix-socket (cap/unix_sock.h): the shared entry rules with their wildcard, the
# declared set, and one exchange over the poll backend against an AF_UNIX
# server thread.
$(BUILDDIR)/test_unix_sock: $(TESTDIR)/hull/test_unix_sock.c $(BUILDDIR)/cap_unix_sock.o $(UNIX_PATH_OBJ) $(HOST_TH_OBJ) $(ASYNC_BACKEND_OBJS) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(KEEL_LIB) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(BUILDDIR)/cap_unix_sock.o \
		$(UNIX_PATH_OBJ) $(HOST_TH_OBJ) $(ASYNC_BACKEND_OBJS) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) \
		$(LOG_LOCK_OBJ) $(KEEL_LIB) -lm -lpthread $(LDFLAGS)

$(BUILDDIR)/test_base64: $(TESTDIR)/hull/test_base64.c $(BASE64_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(BASE64_OBJ) $(LDFLAGS)

# shared/req_limit.h is header-only (the request concurrency limiter).
$(BUILDDIR)/test_req_limit: $(TESTDIR)/hull/test_req_limit.c $(INCDIR)/hull/shared/req_limit.h $(INCDIR)/hull/limits/input.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(LDFLAGS)

# utils/url.h is header-only; the test needs nothing linked.
$(BUILDDIR)/test_url: $(TESTDIR)/hull/test_url.c $(SRCDIR)/hull/utils/url.h $(SRCDIR)/hull/utils/hex.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(LDFLAGS)

# Host facts + user-facing command rendering (src/hull/shared/host.c). Leaf
# util, libc only - the artifact-suffix and PATH-split contracts that keep
# Windows and POSIX output correct. No deps.
$(BUILDDIR)/test_host: $(TESTDIR)/hull/test_host.c $(HOST_TH_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(HOST_TH_OBJ) $(LDFLAGS)

# The manifest's secrets out of the environment (H9): the store, host_match's
# "$VAR" hook and the seal arena only.
# Compile only the test's copy with a one-call unsetenv observer. This
# validates zeroing while libc still owns the allocation; reading the old
# getenv pointer after unsetenv is undefined and ASan correctly rejects it.
SECRET_ENV_TEST_OBJ := $(BUILDDIR)/secret_env_test.o
$(SECRET_ENV_TEST_OBJ): $(SRCDIR)/hull/shared/secret_env.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -Dunsetenv=hl_test_unsetenv -c -o $@ $<
$(BUILDDIR)/test_secret_env: $(TESTDIR)/hull/test_secret_env.c $(SECRET_ENV_TEST_OBJ) $(HOST_MATCH_OBJ) $(SH_SEAL_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SECRET_ENV_TEST_OBJ) $(HOST_MATCH_OBJ) $(SH_SEAL_ARENA_OBJ) $(LDFLAGS)

# The TypeScript compiler lookup + its diagnostic line (shared/type_check.c).
$(BUILDDIR)/test_type_check: $(TESTDIR)/hull/test_type_check.c $(TYPE_CHECK_OBJ) $(HOST_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(TYPE_CHECK_OBJ) $(HOST_OBJ) $(LDFLAGS)

# CLI logging policy (src/hull/shared/cli_log.c). Needs the vendored log.c it
# configures, and nothing else.
# -DHL_CLI_LOG_TEST_HOOKS exposes the suspend-flag reset (production suspend is
# one-way). cli_log.c is COMPILED INTO the test here rather than linking the
# shared object, so the hook exists only in this binary - the platform lib and
# the hull binary never carry it.
$(BUILDDIR)/test_cli_log: $(TESTDIR)/hull/test_cli_log.c $(SRCDIR)/hull/shared/cli_log.c $(LOG_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_CLI_LOG_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SRCDIR)/hull/shared/cli_log.c $(LOG_OBJ) $(LDFLAGS)

# Mapped-spans SDK header (templates/hull_span.h) - native decoder
# / name-lookup / scratch-narrow tests. Freestanding header; the only extra
# include path is -Itemplates for hull_span.h. No deps beyond libc.
$(BUILDDIR)/test_span_sdk: $(TESTDIR)/hull/test_span_sdk.c templates/hull_span.h | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Itemplates -o $@ $< $(LDFLAGS)

# Embedding ABI - links the whole libhull.a the way a native host does,
# so this also link-tests the archive on every `make test`. Only the
# non-sealing surface runs in-process; the sealed path is embed-c-smoke.
$(BUILDDIR)/test_embed: $(TESTDIR)/hull/test_embed.c $(BUILDDIR)/libhull.a $(KEEL_LIB) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(BUILDDIR)/libhull.a $(KEEL_LIB) $(BUILDDIR)/libhull.a $(WGPU_LIB) $(WGPU_FRAMEWORKS) -lm -lpthread $(LDFLAGS)

# Arena lifetime helpers - mark/rewind/strdup/memdup over sh_arena.
# Needs only the alloc wrapper + the sh_arena bump allocator.
$(BUILDDIR)/test_arena: $(TESTDIR)/hull/test_arena.c $(ALLOC_OBJ) $(SH_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(ALLOC_OBJ) $(SH_ARENA_OBJ) $(LDFLAGS)

# Event-loop thread-affinity assertions - needs only the helper TU + pthread.
# The death test self-skips unless HL_THREAD_AFFINITY_CHECKS is defined
# (DEBUG / MSAN / TSAN builds).
$(BUILDDIR)/test_thread_affinity: $(TESTDIR)/hull/test_thread_affinity.c $(THREAD_AFFINITY_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(THREAD_AFFINITY_OBJ) -lpthread $(LDFLAGS)

# Sealed arena - POSIX-only, no deps beyond libc + mmap/mprotect.
# Links Hull's locally-instrumented copy ($(SH_SEAL_ARENA_OBJ)) ahead
# of libkeel.a so MSan can see the init writes.
$(BUILDDIR)/test_seal_arena: $(TESTDIR)/hull/test_seal_arena.c $(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) $(LDFLAGS)

# Manifest seal - exercises hl_manifest_seal end-to-end (round-trip
# + read-after-seal + fork+SIGSEGV write-after-seal death test).
# Links only manifest.o (the shared / runtime-free part) - manifest_lua
# and manifest_js are NOT needed since the fixture builds the manifest
# by hand, and pulling them in would force a QuickJS + Lua link.
$(BUILDDIR)/test_manifest_seal: $(TESTDIR)/hull/test_manifest_seal.c $(BUILDDIR)/manifest.o $(BUILDDIR)/cap_exec.o $(HOST_MATCH_OBJ) $(HTTP_UNIX_OBJ) $(UNIX_PATH_OBJ) $(ALLOC_OBJ) $(SH_ARENA_OBJ) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(BUILDDIR)/manifest.o $(BUILDDIR)/cap_exec.o $(HOST_MATCH_OBJ) $(HTTP_UNIX_OBJ) $(UNIX_PATH_OBJ) $(ALLOC_OBJ) $(SH_ARENA_OBJ) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(KEEL_LIB) -lpthread $(LDFLAGS)

# QuickJS HULL PATCH 0009 test seam (audit 40): test_js links a second copy
# of quickjs.c built with -DQJS_HULL_TEST_HOOKS, which compiles in
# JS_TestForceAtomHash (every atom hashes to one constant). Production
# objects never carry it.
QJS_TESTHOOK_OBJ := $(BUILDDIR)/qjs_quickjs_testhooks.o
QJS_TEST_OBJS := $(filter-out $(BUILDDIR)/qjs_quickjs.o,$(QJS_OBJS)) $(QJS_TESTHOOK_OBJ)
$(QJS_TESTHOOK_OBJ): $(QJS_DIR)/quickjs.c $(QJS_DIR)/quickjs.h | $(BUILDDIR)
	$(CC) $(QJS_CFLAGS) -DQJS_HULL_TEST_HOOKS -I$(QJS_DIR) -c -o $@ $<

# Engine complexity tests (audit convergence §6.5): each listed QuickJS / Lua
# builtin at n and 2n on worst-case-shaped ordinary inputs, t(2n)/t(n) < 3.2.
# The raw vendored engines (Hull's patches, no Hull runtime), QuickJS with the
# test hooks for the one forced-collision case. Not part of `make test`
# (timing-based, ~30-60 s); CI runs it as its own job, and a QuickJS / Lua
# upgrade must pass it. The DuckDB SQL-text scanners (cap/db_common.c, which
# needs only shared/host.c) are timed here as well (#1375).
COMPLEXITY_SQL_OBJS := $(BUILDDIR)/cap_db_common.o $(HOST_OBJ)
$(BUILDDIR)/test_complexity: $(TESTDIR)/complexity/complexity.c $(QJS_TEST_OBJS) $(LUA_OBJS) $(COMPLEXITY_SQL_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DQJS_HULL_TEST_HOOKS -Iinclude -I$(QJS_DIR) -I$(LUA_DIR) -o $@ $< $(QJS_TEST_OBJS) $(LUA_OBJS) $(COMPLEXITY_SQL_OBJS) -lm -lpthread $(LDFLAGS)

.PHONY: complexity
complexity: $(BUILDDIR)/test_complexity
	$(BUILDDIR)/test_complexity

# JS runtime test - needs QuickJS + JS runtime objects + manifest (JS-only to avoid Lua link deps)
$(BUILDDIR)/test_js: $(TESTDIR)/hull/runtime/js/test_js.c $(TEST_COMMON_DEPS) $(MANIFEST_JS_OBJ) $(MODULE_OBJ) $(CAP_TEST_JS_OBJ) $(STDLIB_FEATURE_OBJ) $(APP_ENTRIES_DEFAULT_OBJ) $(STDLIB_REGISTRY_O) $(STDLIB_RT_REGISTRY_OBJS) $(STDLIB_TOOLCHAIN_REGISTRY_O) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(RUNTIME_CACHE_COMMON_OBJ) $(JS_RT_OBJS) $(QJS_TEST_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DQJS_HULL_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(TEST_CAP_OBJS) $(CAP_TEST_JS_OBJ) $(STDLIB_FEATURE_OBJ) $(JS_RT_OBJS) $(MANIFEST_JS_OBJ) $(MODULE_OBJ) $(APP_ENTRIES_DEFAULT_OBJ) $(STDLIB_REGISTRY_O) $(STDLIB_RT_REGISTRY_OBJS) $(STDLIB_TOOLCHAIN_REGISTRY_O) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(CACERT_OBJ) $(TLS_CLIENT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(RUNTIME_CACHE_COMMON_OBJ) $(ALLOC_OBJ) $(ASYNC_OBJ) $(ASYNC_BACKEND_OBJS) $(NET_BACKEND_OBJS) $(COMPRESS_OBJ) $(MINIZ_OBJ) $(WORKER_DB_OBJ) $(WORKER_WASM_OBJ) $(WORKER_GPU_OBJ) $(WAMR_OBJS) $(QJS_TEST_OBJS) \
		$(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) $(MBEDTLS_OBJS) $(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(STB_OBJ) $(WGPU_LIB) $(WGPU_FRAMEWORKS) -lm -lpthread $(LDFLAGS)

# The TUI fault test includes the binding and supplies only its dependency
# seams. Discard unrelated binding functions instead of linking real terminal IO.
ifeq ($(UNAME_S),Darwin)
JS_TUI_POLL_GC := -Wl,-dead_strip
else
JS_TUI_POLL_GC := -Wl,--gc-sections
endif
$(BUILDDIR)/test_js_tui_poll: $(TESTDIR)/hull/test_js_tui_poll.c $(SRCDIR)/hull/runtime/js/mod_tui.c $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -ffunction-sections -fdata-sections \
		-o $@ $< $(QJS_OBJS) $(LDFLAGS) $(JS_TUI_POLL_GC) -lm -lpthread

# The Lua twin of test_js_tui_poll: the binding included, its seams stubbed.
$(BUILDDIR)/test_lua_tui_poll: $(TESTDIR)/hull/test_lua_tui_poll.c $(SRCDIR)/hull/runtime/lua/mod_tui.c $(LUA_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -ffunction-sections -fdata-sections \
		-o $@ $< $(LUA_OBJS) $(LDFLAGS) $(JS_TUI_POLL_GC) -lm -lpthread

# Lua runtime test - needs Lua + Lua runtime objects + manifest (Lua-only) + cap_tool + build_assets
# The Lua-only build compiles JS objects without HL_ENABLE_JS, so they cannot
# provide the JS runtime symbols that test_lua does not use in that profile.
TEST_LUA_JS_RT_OBJS := $(if $(filter lua,$(RUNTIME)),,$(JS_RT_OBJS))
$(BUILDDIR)/test_lua: $(TESTDIR)/hull/runtime/lua/test_lua.c $(TEST_COMMON_DEPS) $(CAP_TOOL_OBJ) $(CAP_TEST_LUA_OBJ) $(BUILD_ASSET_OBJ) $(BUILDDIR)/cmd_doctor.o $(BUILDDIR)/cmd_dev.o $(CMD_TOOLS_OBJ) $(BUILDDIR)/compiler.o $(COSMOCC_ID_OBJ) $(OBJ_EMIT_OBJ) $(LINKER_SYSTEM_OBJ) $(LINKER_LLD_OBJ) $(LINKER_ZIG_OBJ) $(BUNDLED_OBJS_OBJ) $(BUILDDIR)/tool.o $(BUILDDIR)/tool_orchestration.o $(BUILDDIR)/sandbox.o $(BUILDDIR)/sandbox_tool.o $(AGENT_LIB_OBJ) $(AGENT_API_OBJ) $(STDLIB_FEATURE_OBJ) $(APP_CONTEXT_OBJ) $(APP_CONTEXT_RT_OBJ) $(MIGRATE_OBJ) $(MANIFEST_OBJ) $(MODULE_OBJ) $(APP_ENTRIES_DEFAULT_OBJ) $(STDLIB_REGISTRY_O) $(STDLIB_RT_REGISTRY_OBJS) $(STDLIB_TOOLCHAIN_REGISTRY_O) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(RUNTIME_CACHE_COMMON_OBJ) $(LUA_RT_OBJS) $(TEST_LUA_JS_RT_OBJS) $(LUA_OBJS) $(QJS_OBJS) $(RUNTIME_FACTORY_OBJ) $(RUNTIME_FACTORY_NONE_OBJ) $(STATIC_OBJ) $(TEST_RUNNER_OBJ) $(TOOLS_INSTALL_OBJ) $(PLATFORM_SIG_OBJ) $(EMBEDDED_PLATFORM_SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(CACERT_OBJ) $(FRONTEND_JS_LINK_OBJS) $(PLEDGE_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(TEST_CAP_OBJS) $(CAP_TOOL_OBJ) $(CAP_TEST_LUA_OBJ) $(BUILD_ASSET_OBJ) $(BUILDDIR)/cmd_doctor.o $(BUILDDIR)/cmd_dev.o $(CMD_TOOLS_OBJ) $(BUILDDIR)/compiler.o $(COSMOCC_ID_OBJ) $(OBJ_EMIT_OBJ) $(LINKER_SYSTEM_OBJ) $(LINKER_LLD_OBJ) $(LINKER_ZIG_OBJ) $(BUNDLED_OBJS_OBJ) $(BUILDDIR)/tool.o $(BUILDDIR)/tool_orchestration.o $(BUILDDIR)/sandbox.o $(BUILDDIR)/sandbox_tool.o $(BUILDDIR)/cacert.o $(TLS_CLIENT_OBJ) $(TOOLS_INSTALL_OBJ) $(PLATFORM_SIG_OBJ) $(EMBEDDED_PLATFORM_SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(AGENT_LIB_OBJ) $(AGENT_API_OBJ) $(STDLIB_FEATURE_OBJ) $(APP_CONTEXT_OBJ) $(APP_CONTEXT_RT_OBJ) $(MIGRATE_OBJ) $(LUA_RT_OBJS) $(TEST_LUA_JS_RT_OBJS) $(MANIFEST_OBJ) $(MODULE_OBJ) $(APP_ENTRIES_DEFAULT_OBJ) $(STDLIB_REGISTRY_O) $(STDLIB_RT_REGISTRY_OBJS) $(STDLIB_TOOLCHAIN_REGISTRY_O) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(RUNTIME_CACHE_COMMON_OBJ) $(RUNTIME_FACTORY_OBJ) $(RUNTIME_FACTORY_NONE_OBJ) $(STATIC_OBJ) $(TEST_RUNNER_OBJ) $(ALLOC_OBJ) $(ASYNC_OBJ) $(ASYNC_BACKEND_OBJS) $(NET_BACKEND_OBJS) $(COMPRESS_OBJ) $(MINIZ_OBJ) $(WORKER_DB_OBJ) $(WORKER_WASM_OBJ) $(WORKER_GPU_OBJ) $(WAMR_OBJS) $(LUA_OBJS) $(QJS_OBJS) \
		$(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) $(MBEDTLS_OBJS) $(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(STB_OBJ) $(WGPU_LIB) $(WGPU_FRAMEWORKS) $(FRONTEND_JS_LINK_OBJS) $(PLEDGE_OBJS) -lm -lpthread $(LDFLAGS)

# Tool hardening test - cap/tool.c compiled without runtime flags (self-contained C functions)
CAP_TOOL_NONE_OBJ := $(BUILDDIR)/cap_tool_none.o
$(CAP_TOOL_NONE_OBJ): $(SRCDIR)/hull/cap/tool.c | $(BUILDDIR)
	$(CC) $(filter-out -DHL_ENABLE_LUA -DHL_ENABLE_JS,$(CFLAGS)) $(INCLUDES) -c -o $@ $<

# TOOLS_INSTALL_OBJ (pure-libc registry + hl_tools_lookup_path) is needed for
# tool-resolution symbols referenced by the compiler backend.
$(BUILDDIR)/test_tool: $(TESTDIR)/hull/cap/test_tool.c $(CAP_TOOL_NONE_OBJ) $(COMPILER_OBJ) $(TOOLS_INSTALL_OBJ) $(FS_UTIL_OBJ) $(HOST_OBJ) $(BUILD_ASSET_OBJ) $(BUILDDIR)/cap_audit.o $(SH_JSON_OBJ) $(SH_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(filter-out -DHL_ENABLE_LUA -DHL_ENABLE_JS,$(CFLAGS)) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(CAP_TOOL_NONE_OBJ) $(COMPILER_OBJ) $(TOOLS_INSTALL_OBJ) $(FS_UTIL_OBJ) $(HOST_OBJ) $(BUILD_ASSET_OBJ) $(BUILDDIR)/cap_audit.o $(SH_JSON_OBJ) $(SH_ARENA_OBJ) $(LDFLAGS)

# Compiler vtable tests
COMPILER_TEST_DEPS := $(TEST_CAP_OBJS) $(ALLOC_OBJ) $(ASYNC_OBJ) $(COMPRESS_OBJ) $(MINIZ_OBJ) $(WORKER_DB_OBJ) $(WORKER_WASM_OBJ) $(WORKER_GPU_OBJ) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACERT_OBJ) $(TLS_CLIENT_OBJ) $(WAMR_OBJS) $(MBEDTLS_OBJS) $(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) $(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(STB_OBJ)

$(BUILDDIR)/test_compiler: $(TESTDIR)/hull/compiler/test_compiler.c $(COMPILER_OBJ) $(TOOLS_INSTALL_OBJ) $(FS_UTIL_OBJ) $(HOST_OBJ) $(CAP_TOOL_NONE_OBJ) $(BUILD_ASSET_OBJ) $(BUILDDIR)/cap_audit.o $(SH_JSON_OBJ) $(SH_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(filter-out -DHL_ENABLE_LUA -DHL_ENABLE_JS,$(CFLAGS)) $(INCLUDES) -I$(VENDDIR) -o $@ \
		$(TESTDIR)/hull/compiler/test_compiler.c \
		$(COMPILER_OBJ) $(TOOLS_INSTALL_OBJ) $(FS_UTIL_OBJ) $(HOST_OBJ) \
		$(CAP_TOOL_NONE_OBJ) $(BUILD_ASSET_OBJ) \
		$(BUILDDIR)/cap_audit.o $(SH_JSON_OBJ) $(SH_ARENA_OBJ) -lm $(LDFLAGS)

# The app-build cosmocc identity (warning only): the identity object, its
# PATH resolution (compiler.o -> tool spawn) and the cap SHA-256.
$(BUILDDIR)/test_cosmocc_identity: $(TESTDIR)/hull/compiler/test_cosmocc_identity.c $(COSMOCC_ID_OBJ) $(COMPILER_OBJ) $(TOOLS_INSTALL_OBJ) $(FS_UTIL_OBJ) $(HOST_OBJ) $(CAP_TOOL_NONE_OBJ) $(BUILD_ASSET_OBJ) $(BUILDDIR)/cap_audit.o $(BUILDDIR)/cap_crypto.o $(BUILDDIR)/cap_crypto_hmac_mbedtls.o $(BUILDDIR)/cap_crypto_aead_mbedtls.o $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(MBEDTLS_OBJS) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(filter-out -DHL_ENABLE_LUA -DHL_ENABLE_JS,$(CFLAGS)) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(COSMOCC_ID_OBJ) $(COMPILER_OBJ) $(TOOLS_INSTALL_OBJ) $(FS_UTIL_OBJ) $(HOST_OBJ) \
		$(CAP_TOOL_NONE_OBJ) $(BUILD_ASSET_OBJ) $(BUILDDIR)/cap_audit.o $(BUILDDIR)/cap_crypto.o \
		$(BUILDDIR)/cap_crypto_hmac_mbedtls.o $(BUILDDIR)/cap_crypto_aead_mbedtls.o \
		$(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(MBEDTLS_OBJS) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) -lm $(LDFLAGS)

# Command dispatcher test - needs full command set (symbol resolution for command table)
$(BUILDDIR)/test_dispatch: $(TESTDIR)/hull/commands/test_dispatch.c $(CMD_OBJS) $(SERVE_OBJ) $(CAP_TOOL_OBJ) $(CAP_TEST_OBJ) $(TOOL_OBJ) $(SANDBOX_OBJ) $(SANDBOX_TOOL_OBJ) $(SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(TOOLS_INSTALL_OBJ) $(PLATFORM_SIG_OBJ) $(EMBEDDED_PLATFORM_SIG_OBJ) $(TEST_RUNNER_OBJ) $(RUNTIME_FACTORY_OBJ) $(RUNTIME_FACTORY_NONE_OBJ) $(STATIC_OBJ) $(MIGRATE_OBJ) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(CACERT_OBJ) $(CA_TRUST_OBJ) $(TLS_CLIENT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(CSP_OBJ) $(SBOM_OBJ) $(STDLIB_FEATURE_OBJ) $(APP_CONTEXT_OBJ) $(APP_CONTEXT_RT_OBJ) $(AGENT_LIB_OBJ) $(AGENT_API_OBJ) $(TEST_COMMON_DEPS) $(RT_OBJS) $(VEND_OBJS) $(MBEDTLS_OBJS) $(MANIFEST_OBJ) $(MODULE_OBJ) $(BUILD_ASSET_OBJ) $(COMPILER_OBJ) $(COSMOCC_ID_OBJ) $(OBJ_EMIT_OBJ) $(LINKER_SYSTEM_OBJ) $(LINKER_LLD_OBJ) $(LINKER_ZIG_OBJ) $(BUNDLED_OBJS_OBJ) $(APP_ENTRIES_DEFAULT_OBJ) $(STDLIB_REGISTRY_O) $(STDLIB_RT_REGISTRY_OBJS) $(STDLIB_TOOLCHAIN_REGISTRY_O) $(FRONTEND_JS_LINK_OBJS) $(PLEDGE_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(CMD_OBJS) $(SERVE_OBJ) $(CAP_TOOL_OBJ) $(CAP_TEST_OBJ) $(TOOL_OBJ) $(SANDBOX_OBJ) $(SANDBOX_TOOL_OBJ) $(SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(TOOLS_INSTALL_OBJ) $(PLATFORM_SIG_OBJ) $(EMBEDDED_PLATFORM_SIG_OBJ) $(TEST_RUNNER_OBJ) $(RUNTIME_FACTORY_OBJ) $(RUNTIME_FACTORY_NONE_OBJ) $(STATIC_OBJ) $(MIGRATE_OBJ) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) $(CACERT_OBJ) $(CA_TRUST_OBJ) $(TLS_CLIENT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(CSP_OBJ) $(SBOM_OBJ) $(STDLIB_FEATURE_OBJ) $(APP_CONTEXT_OBJ) $(APP_CONTEXT_RT_OBJ) $(AGENT_LIB_OBJ) $(AGENT_API_OBJ) \
		$(TEST_CAP_OBJS) $(RT_OBJS) $(MANIFEST_OBJ) $(MODULE_OBJ) $(BUILD_ASSET_OBJ) $(COMPILER_OBJ) $(COSMOCC_ID_OBJ) $(OBJ_EMIT_OBJ) $(LINKER_SYSTEM_OBJ) $(LINKER_LLD_OBJ) $(LINKER_ZIG_OBJ) $(BUNDLED_OBJS_OBJ) $(APP_ENTRIES_DEFAULT_OBJ) $(STDLIB_REGISTRY_O) $(STDLIB_RT_REGISTRY_OBJS) $(STDLIB_TOOLCHAIN_REGISTRY_O) $(ALLOC_OBJ) $(ASYNC_OBJ) $(ASYNC_BACKEND_OBJS) $(NET_BACKEND_OBJS) $(COMPRESS_OBJ) $(MINIZ_OBJ) $(WORKER_DB_OBJ) $(WORKER_WASM_OBJ) $(WORKER_GPU_OBJ) $(WAMR_OBJS) $(VEND_OBJS) \
		$(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) $(MBEDTLS_OBJS) $(SQLITE_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(SH_ARENA_OBJ) $(SH_JSON_OBJ) $(TWEETNACL_OBJ) $(BCRYPT_OBJS) $(STB_OBJ) $(FRONTEND_JS_LINK_OBJS) $(PLEDGE_OBJS) $(WGPU_LIB) $(WGPU_FRAMEWORKS) -lm -lpthread $(LDFLAGS)

# Signature verification test - needs crypto + app_entries_default + vfs.
# Override HL_PLATFORM_PUBKEY_HEX to the all-zeros placeholder for this
# test only: the fixture's create_test_package_sig generates a fresh
# local platform keypair on every run, so the production (gethull.dev)
# pinning check at signature.c §5 would always reject it. Both §5
# (per-app platform layer) and §5b (v0.1.3 gethull layer) treat the
# all-zeros sentinel as "no pinned key, skip pinning", which is exactly
# what the test wants. The override must apply to signature.c, not just
# the test TU, so we compile a test-specific signature object.
# Each test consumer also passes no_verify_platform=1 to
# hl_verify_startup as belt-and-suspenders.
$(BUILDDIR)/signature_testpk.o: src/hull/signature.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) \
		'-DHL_PLATFORM_PUBKEY_HEX="0000000000000000000000000000000000000000000000000000000000000000"' \
		-c -o $@ $<

$(BUILDDIR)/test_signature: $(TESTDIR)/hull/test_signature.c $(BUILDDIR)/signature_testpk.o $(PLATFORM_SIG_OBJ) $(EMBEDDED_PLATFORM_SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(CACERT_OBJ) $(APP_ENTRIES_DEFAULT_OBJ) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(BUILDDIR)/signature_testpk.o $(PLATFORM_SIG_OBJ) $(EMBEDDED_PLATFORM_SIG_OBJ) \
		$(RELEASE_OBJ) $(RELEASE_IO_OBJ) \
		$(APP_ENTRIES_DEFAULT_OBJ) $(TEST_COMMON_LIBS) $(LDFLAGS)

# Release manifest sign/verify test - needs release.c + crypto
$(BUILDDIR)/test_release: $(TESTDIR)/hull/test_release.c $(RELEASE_OBJ) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(RELEASE_OBJ) $(TEST_COMMON_LIBS) $(LDFLAGS)

# Tool registry + path helpers - standalone module, no runtime deps.
# cap_tar.o: extracted_bundle_resolves_like_doctor_resolves installs through the
# REAL extractor (hl_tar_extract) rather than faking a layout with chmod, so the
# install -> resolve seam is covered the way `hull tools install` + `hull doctor`
# actually exercise it.
$(BUILDDIR)/test_tools_install: $(TESTDIR)/hull/test_tools_install.c $(TOOLS_INSTALL_OBJ) $(FS_UTIL_OBJ) $(HOST_OBJ) $(BUILDDIR)/cap_tar.o | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(TOOLS_INSTALL_OBJ) $(FS_UTIL_OBJ) $(HOST_OBJ) $(BUILDDIR)/cap_tar.o $(LDFLAGS)

# release_io/sbom/verify_self now hash via the cap layer's self-contained
# SHA-256 (hl_cap_crypto_sha256) instead of mbedtls_sha256, so these focused
# test binaries must link cap/crypto.o - plus its TweetNaCl (SHA-512/ed25519)
# dependency and the mbedTLS HMAC + AEAD backends it references in HTTP builds
# (the AEAD default names the mbedTLS backend on a TLS-full base so a plain
# archive link pulls that TU; every consumer here already links MBEDTLS_OBJS).
CRYPTO_TEST_OBJS := $(BUILDDIR)/cap_crypto.o $(BUILDDIR)/cap_crypto_hmac_mbedtls.o \
                    $(BUILDDIR)/cap_crypto_aead_mbedtls.o $(TWEETNACL_OBJ) $(BCRYPT_OBJS)

# Shared release I/O helpers (platform id, SHA-256, manifest parse,
# atomic write). Skipped on HL_ENABLE_HTTP_CLIENT=0 builds where the
# helper module isn't compiled in.
ifneq ($(HL_ENABLE_HTTP_CLIENT),0)
# release_io.c is COMPILED here (not linked as $(RELEASE_IO_OBJ)) with
# -DHL_RELEASE_IO_TEST_HOOKS so the self-update fault-injection hooks
# (HULL_FORCE_DEFERRED_SWAP / HULL_TEST_SWAP_FAIL) exist ONLY in this test
# binary - they are compiled out of the production object that hull links.
# Mirrors test_pg_conn's -DHL_PG_NO_TLS source-compile pattern.
$(BUILDDIR)/test_release_io: $(TESTDIR)/hull/test_release_io.c $(SRCDIR)/hull/release_io.c $(RELEASE_OBJ) $(HEX_OBJ) $(CACERT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(CRYPTO_TEST_OBJS) $(MBEDTLS_OBJS) $(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_RELEASE_IO_TEST_HOOKS $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SRCDIR)/hull/release_io.c $(RELEASE_OBJ) $(HEX_OBJ) $(CACERT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(CRYPTO_TEST_OBJS) $(MBEDTLS_OBJS) $(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) -lm -lpthread $(LDFLAGS)
endif

# Verify-self helpers test. Reuses release_io.{c,h} for asset-name,
# checksum-line lookup, SHA-256, and self-path resolution. Same link
# dependencies as test_release_io.
ifneq ($(HL_ENABLE_HTTP_CLIENT),0)
$(BUILDDIR)/test_verify_self: $(TESTDIR)/hull/test_verify_self.c $(RELEASE_IO_OBJ) $(RELEASE_OBJ) $(HEX_OBJ) $(CACERT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(CRYPTO_TEST_OBJS) $(MBEDTLS_OBJS) $(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(RELEASE_IO_OBJ) $(RELEASE_OBJ) $(HEX_OBJ) $(CACERT_OBJ) $(TLS_TRANSPORT_OBJ) $(TLS_TRANSPORT_STUB_OBJ) $(CRYPTO_TEST_OBJS) $(MBEDTLS_OBJS) $(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) -lm -lpthread $(LDFLAGS)
endif

# Platform-sig helpers - reuses release.c (sign/verify) +
# release_io.c (find_checksum), so the test pulls those plus their
# transitive crypto deps. Available on all builds.
ifneq ($(HL_ENABLE_HTTP_CLIENT),0)
$(BUILDDIR)/test_platform_sig: $(TESTDIR)/hull/test_platform_sig.c $(PLATFORM_SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(CACERT_OBJ) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(PLATFORM_SIG_OBJ) $(RELEASE_OBJ) $(RELEASE_IO_OBJ) $(TEST_COMMON_LIBS) $(LDFLAGS)
endif

# Static file serving test - needs static middleware + vfs + keel
$(BUILDDIR)/test_static: $(TESTDIR)/hull/test_static.c $(STATIC_OBJ) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(STATIC_OBJ) $(TEST_COMMON_LIBS) $(LDFLAGS)

# Migration runner + default-DB path check (audit 25) - migrate.o + the cap
# layer (SQLite). Discovery drops it on a SQLite-less build (above).
$(BUILDDIR)/test_migrate: $(TESTDIR)/hull/test_migrate.c $(MIGRATE_OBJ) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(MIGRATE_OBJ) $(TEST_COMMON_LIBS) $(LDFLAGS)

# VFS test - standalone module, no runtime deps
# vfs.c with its seal-failure hook (H10): test_vfs only.
VFS_TH_OBJ := $(BUILDDIR)/vfs_th.o
$(VFS_TH_OBJ): $(SRCDIR)/hull/vfs.c $(INCDIR)/hull/vfs.h | $(BUILDDIR)
	$(CC) $(CFLAGS) -DHL_VFS_TEST_HOOKS $(INCLUDES) -c -o $@ $<
$(BUILDDIR)/test_vfs: $(TESTDIR)/hull/test_vfs.c $(VFS_TH_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(SH_SEAL_ARENA_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(VFS_TH_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) $(SH_SEAL_ARENA_OBJ) $(LDFLAGS)

# Object emitter test - standalone (obj_emit.o + utest only). Validates the
# ELF/Mach-O/COFF app_registry serialization structurally; the link+run
# round-trip lives in e2e_compiler_free.sh.
$(BUILDDIR)/test_obj_emit: $(TESTDIR)/hull/test_obj_emit.c $(OBJ_EMIT_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(OBJ_EMIT_OBJ) $(LDFLAGS)

# SBOM test - exercises the data table + all four format functions +
# embedded-blob SHA-256 cache. Links against sbom.o + cacert.o + mbedTLS;
# nothing else. If SBOM accidentally pulls in other Hull subsystems,
# this link line will need to grow - that's the orthogonality canary.
$(BUILDDIR)/test_sbom: $(TESTDIR)/hull/test_sbom.c $(SBOM_OBJ) $(HEX_OBJ) $(CACERT_OBJ) $(SH_SEAL_ARENA_OBJ) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) $(CRYPTO_TEST_OBJS) $(MBEDTLS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(SBOM_OBJ) $(HEX_OBJ) $(CACERT_OBJ) $(SH_SEAL_ARENA_OBJ) $(SH_JSON_OBJ) $(SH_ARENA_OBJ) $(CRYPTO_TEST_OBJS) $(MBEDTLS_OBJS) $(LDFLAGS)

# Path-normalize test - standalone, exercises hl_path_normalize directly
# so a regression in the helper is caught here rather than only via the
# runtime module loaders that consume it.
$(BUILDDIR)/test_path_normalize: $(TESTDIR)/hull/test_path_normalize.c $(PATH_NORM_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(PATH_NORM_OBJ) $(LDFLAGS)

# Async backend tests - exercise the HlAsyncBackend vtable.
# test_async_backend covers whichever backend hl_async_backend() returns
# (keel on HTTP=1, poll on HTTP=0). test_async_backend_poll always
# pins the poll backend by name, so it runs on both build flavors.
# $(SH_SEAL_ARENA_OBJ) $(KEEL_LIB) is a real prerequisite (not just a recipe arg): without it a -j
# build can start the link before vendor/keel/libkeel.a is built and fail with
# "cannot find vendor/keel/libkeel.a".
$(BUILDDIR)/test_async_backend: $(TESTDIR)/hull/test_async_backend.c $(ASYNC_BACKEND_OBJS) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(KEEL_LIB) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(ASYNC_BACKEND_OBJS) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) \
		$(KEEL_LIB) -lm -lpthread $(LDFLAGS)

$(BUILDDIR)/test_async_keel_oom: $(TESTDIR)/hull/test_async_keel_oom.c $(ASYNC_BACKEND_OBJS) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(KEEL_LIB) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(ASYNC_BACKEND_OBJS) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) \
		$(KEEL_LIB) -lm -lpthread $(LDFLAGS)

$(BUILDDIR)/test_async_backend_poll: $(TESTDIR)/hull/test_async_backend_poll.c $(ASYNC_BACKEND_OBJS) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) $(KEEL_LIB) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(ASYNC_BACKEND_OBJS) $(SH_SEAL_ARENA_OBJ) $(LOG_OBJ) $(LOG_LOCK_OBJ) \
		$(KEEL_LIB) -lm -lpthread $(LDFLAGS)

# Compile the actual poll backend with allocation fault injection.
$(BUILDDIR)/test_async_poll_oom: $(TESTDIR)/hull/test_async_poll_oom.c $(SRCDIR)/hull/async/poll.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< -lm -lpthread $(LDFLAGS)

# Module registry - standalone, only links the registry object
$(BUILDDIR)/test_module_registry: $(TESTDIR)/hull/test_module_registry.c $(MODULE_REGISTRY_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(MODULE_REGISTRY_OBJ) $(LDFLAGS)

# Module resolver - needs the registry plus the manifest types
# cap_gpu_feature.o / cap_tui_feature.o supply the weak hl_gpu_feature_backends /
# hl_tui_feature_present the resolver now consults (composed-feature GPU + TUI
# caps). Both are base-resident, so always available.
$(BUILDDIR)/test_module_resolver: $(TESTDIR)/hull/test_module_resolver.c $(MODULE_OBJ) $(BUILDDIR)/cap_gpu_feature.o $(BUILDDIR)/cap_tui_feature.o | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(MODULE_OBJ) $(BUILDDIR)/cap_gpu_feature.o $(BUILDDIR)/cap_tui_feature.o $(REGRESSION_STUBS) $(LDFLAGS)

# CA bundle test - links against cacert.o and mbedTLS for parse verification.
# A build that links no TLS (HL_LINK_TLS=0: pure-compute) has no mbedTLS to
# parse with, so the parse leg needs HL_LINK_TLS (the Makefile's -D of that gate).
$(BUILDDIR)/test_cacert: $(TESTDIR)/hull/test_cacert.c $(CACERT_OBJ) $(SH_SEAL_ARENA_OBJ) $(MBEDTLS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< \
		$(CACERT_OBJ) $(SH_SEAL_ARENA_OBJ) $(MBEDTLS_OBJS) $(LDFLAGS)

# ── Focused source-frontend test groups (docs/ci_architecture_design.md sections 4, 9) ──
# Build the frontend test binaries FRESH (they embed the current stdlib registry
# via STDLIB_JS_CLI_REGISTRY_O / LUA_OBJS) and run them - the "fresh embedded
# host" a tooling/frontend PR needs, without the full platform matrix. Used by
# the focused CI jobs; runnable locally too.
JS_FRONTEND_TEST_BINS := $(addprefix $(BUILDDIR)/,\
	test_js_session test_js_lexer test_js_parser test_js_conformance \
	test_js_annotations test_js_scope test_js_frontend test_js_generation test_js_fuzz_entry \
	test_js_golden test_js_typescript)

.PHONY: test-js-frontend
test-js-frontend: $(JS_FRONTEND_TEST_BINS)
	@pass=0; fail=0; \
	for t in $(JS_FRONTEND_TEST_BINS); do \
		echo "=== $$(basename $$t) ==="; \
		if HULL_QUIET_AOT=1 $$t; then pass=$$((pass+1)); else fail=$$((fail+1)); fi; \
	done; \
	echo "test-js-frontend: $$pass ok, $$fail failed"; \
	[ $$fail -eq 0 ]

.PHONY: test-lua-frontend
test-lua-frontend: $(BUILDDIR)/test_lua_source
	$(BUILDDIR)/test_lua_source

test: $(TEST_BINS)
	@echo "Running tests..."
	@pass=0; fail=0; total=0; \
	for t in $(TEST_BINS); do \
		total=$$((total + 1)); \
		echo "=== $$(basename $$t) ==="; \
		if HULL_QUIET_AOT=1 $$t; then \
			pass=$$((pass + 1)); \
		else \
			fail=$$((fail + 1)); \
		fi; \
	done; \
	echo ""; \
	echo "$$pass/$$total tests passed"; \
	if [ $$fail -gt 0 ]; then exit 1; fi

# The ownership control needs the opt-in AbortSignal runtime. Keep it in the
# ordinary enabled-profile test target, alongside its full native regression.
ifeq ($(ABORT_SIGNAL_ENABLED),1)
include tests/web_platform/abort_ownership.mk
test: test-abort-ownership
endif

# The adapter is available only in the opt-in Fetch + native-server profile.
# Its disconnect regression is part of that profile's ordinary test target.
ifeq ($(HL_ENABLE_RESPONSE_REDIRECT),1)
.PHONY: test-response-redirect
test-response-redirect: $(BUILDDIR)/hull
	python3 tests/web_platform/response_redirect.py $(BUILDDIR)/hull
ifeq ($(HL_ENABLE_WEB_HANDLER),1)
	python3 tests/web_platform/web_handler.py $(BUILDDIR)/hull --redirect
endif
test: test-response-redirect
endif

ifeq ($(HL_ENABLE_WEB_HANDLER),1)
.PHONY: test-web-handler-audit
test-web-handler-audit: $(BUILDDIR)/hull
	python3 tests/web_platform/web_handler.py $(BUILDDIR)/hull
	python3 tests/web_platform/web_handler.py $(BUILDDIR)/hull --vm-thread
test: test-web-handler-audit
ifeq ($(HL_ENABLE_FETCH_FORM_DATA),1)
.PHONY: test-fetch-form-data-handler
test-fetch-form-data-handler: $(BUILDDIR)/hull
	python3 tests/web_platform/form_data_handler.py $(BUILDDIR)/hull
test: test-fetch-form-data-handler
endif
endif

ifeq ($(HL_ENABLE_WEB_RANDOM_UUID),1)
.PHONY: test-random-uuid
test-random-uuid: $(BUILDDIR)/hull
	python3 tests/web_platform/random_uuid.py $(BUILDDIR)/hull
test: test-random-uuid
endif

# The SubtleCrypto bridge is a separate opt-in increment.
ifeq ($(HL_ENABLE_WEB_SUBTLE_CRYPTO),1)
include tests/web_platform/subtle_crypto_lifetime.mk
.PHONY: test-web-subtle-crypto
test-web-subtle-crypto: $(BUILDDIR)/hull
	python3 tests/web_platform/subtle_crypto.py $(BUILDDIR)/hull
test: test-web-subtle-crypto
test: test-web-subtle-crypto-lifetime
ifneq ($(HL_ENABLE_HTTP_SERVER),0)
.PHONY: test-web-subtle-crypto-http
test-web-subtle-crypto-http: $(BUILDDIR)/hull
	python3 tests/web_platform/subtle_crypto_http.py $(BUILDDIR)/hull
test: test-web-subtle-crypto-http
endif
endif

# The Lua ownership regression is a vendored-engine control and can run in
# every profile that includes Lua, including the default combined profile.
ifneq ($(RUNTIME),js)
.PHONY: test-lua-abort-audit
test-lua-abort-audit:
	sh tests/web_platform/lua_abort_ownership.sh
test: test-lua-abort-audit
endif

# ── MSan build (requires clang, Linux only) ────────────────────────
#
# Use MSAN=1 as an internal flag so that CFLAGS/QJS_CFLAGS etc. are set
# inside the Makefile (not on the command line), which avoids:
#  1. CFLAGS leaking into the Keel submodule build
#  2. Shell double-escaping mangling the CONFIG_VERSION string

ifdef MSAN
CFLAGS   := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 \
            -g -O1 -fsanitize=memory,undefined -fno-omit-frame-pointer \
            -D_DEFAULT_SOURCE -DHL_THREAD_AFFINITY_CHECKS
LDFLAGS  := -fsanitize=memory,undefined
# WAMR objects are intentionally NOT -fsanitize=memory-instrumented (see
# mk/vendor/wamr.mk: WAMR_CFLAGS is a fixed base, and sanitizer instrumentation is
# an explicit WAMR_TSAN=1 opt-in with NO MSan analog). So __has_feature(memory_sanitizer)
# is false inside WAMR TUs even in an MSan build. Pass HL_MSAN so WAMR patch 0006's
# targeted __msan_unpoison (which annotates a known shadow-gap false positive at the
# uninstrumented-WAMR / MSan-intercepted-strcmp boundary) compiles in. WAMR_CFLAGS is
# already defined here (mk/vendor/wamr.mk is included at Makefile:426, before this).
WAMR_CFLAGS += -DHL_MSAN
# Vendor TUs: keep MSan (we still want shadow tracking for uninitialized
# reads escaping into Hull code) but drop UBSan. The vendored crypto and
# JS interpreters have well-known "technically UB but works on every
# target" patterns (left shift of negative values in tweetnacl, function-
# pointer casts in quickjs); UBSan flags them as runtime errors, fails
# the CI job, and tells us nothing about Hull's own code. Hull's own
# CFLAGS above still get -fsanitize=memory,undefined.
# -g: Hull's own CFLAGS above carry it, the vendor ones did not, so an MSan
# report landing INSIDE an instrumented vendor TU printed a function name and
# no line -- "js_parse_destructuring_element quickjs.c" with nothing to look
# at. Debug info costs a sanitizer-only build nothing and is the difference
# between a diagnosable report and a guess. (The other vendor blocks below
# have the same gap; adding it where a report actually landed.)
QJS_CFLAGS := -std=gnu11 -g -O1 -w -fsanitize=memory -fno-omit-frame-pointer \
              -DCONFIG_VERSION=\"$(QJS_VERSION)\" -D_GNU_SOURCE -fwrapv
CFLAGS    += -DHL_QJS_VERSION=\"$(QJS_VERSION)\"
LUA_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer \
              -DLUA_USE_POSIX
SQLITE_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer \
                 -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5
LOG_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer \
              -DLOG_USE_COLOR
SH_ARENA_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer
SH_JSON_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer
TWEETNACL_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer
# bcrypt_pbkdf writes the derived key into a CALLER buffer, so it needs
# instrumentation for the same reason mbedTLS does (see the note below):
# uninstrumented, MSan cannot see the write and flags every read of the
# derived key as use-of-uninitialized-value.
BCRYPT_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer -I$(BCRYPT_DIR)
STB_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer
# mbedTLS must be MSan-instrumented too: it writes to caller buffers
# (e.g. mbedtls_sha256 → uint8_t digest[32]). Without instrumentation
# MSan can't see those writes and flags every subsequent read of the
# caller buffer as use-of-uninitialized-value. (Hit by
# test_release_io's sha256_hex_empty.) Preserve the -I paths and
# -DMBEDTLS_CONFIG_FILE from the non-MSan defaults at line 219.
MBEDTLS_CFLAGS := -std=c11 -O1 -w -fsanitize=memory -fno-omit-frame-pointer \
                  -I$(MBEDTLS_DIR)/include -I$(MBEDTLS_DIR)/library -I$(MBEDTLS_DIR) \
                  -DMBEDTLS_CONFIG_FILE='"hull_config.h"'
# Re-add runtime defines (the := above clobbers earlier += additions)
ifeq ($(RUNTIME),js)
  CFLAGS += -DHL_ENABLE_JS
else ifeq ($(RUNTIME),lua)
  CFLAGS += -DHL_ENABLE_LUA
else
  CFLAGS += -DHL_ENABLE_JS -DHL_ENABLE_LUA
endif
ifeq ($(HL_ENABLE_WASM),1)
  CFLAGS += -DHL_ENABLE_WASM
endif
ifeq ($(HL_ENABLE_GPU),1)
  CFLAGS += -DHL_ENABLE_GPU -I$(VENDDIR)/wgpu
endif
ifeq ($(HL_ENABLE_SQLITE),1)
  CFLAGS += -DHL_ENABLE_SQLITE
endif
ifeq ($(HL_ENABLE_POSTGRES),1)
  CFLAGS += -DHL_ENABLE_POSTGRES
endif
ifeq ($(HL_ENABLE_DB),1)
  CFLAGS += -DHL_ENABLE_DB
endif
# Re-add HTTP server/client defines. The Makefile-level
# NET_BACKEND_SRCS gate above keys off $(HL_ENABLE_HTTP_SERVER),
# while async/poll.c's #ifndef HL_ENABLE_HTTP_SERVER stubs key off
# the C macro. If the two disagree the linker sees duplicate
# definitions of hl_net_op_suspend / hl_net_op_complete (net/keel.o
# vs. async/poll.o). Keep them aligned for sanitizer builds.
ifeq ($(HL_ENABLE_HTTP_SERVER),1)
  CFLAGS += -DHL_ENABLE_HTTP_SERVER
endif
ifeq ($(HL_ENABLE_HTTP_CLIENT),1)
  CFLAGS += -DHL_ENABLE_HTTP_CLIENT
endif
ifneq ($(HL_ENABLE_HTTP_ANY),0)
  CFLAGS += -DHL_ENABLE_HTTP
endif
# The mbedTLS crypto backends and the SBOM entries key off it (Makefile).
ifeq ($(HL_LINK_TLS),1)
  CFLAGS += -DHL_LINK_TLS
endif
# Re-add version string (the := above clobbers earlier += additions)
CFLAGS += -DHL_VERSION=\"$(HL_VERSION)\"

# Re-add header-dependency tracking (the := blocks above clobbered the
# DEPFLAGS additions from the standard CFLAGS section).
CFLAGS           += $(DEPFLAGS)
QJS_CFLAGS       += $(DEPFLAGS)
LUA_CFLAGS       += $(DEPFLAGS)
SQLITE_CFLAGS    += $(DEPFLAGS)
LOG_CFLAGS       += $(DEPFLAGS)
SH_ARENA_CFLAGS  += $(DEPFLAGS)
SH_JSON_CFLAGS   += $(DEPFLAGS)
TWEETNACL_CFLAGS += $(DEPFLAGS)
STB_CFLAGS       += $(DEPFLAGS)
endif

msan:
	$(MAKE) clean
	$(MAKE) -C $(KEEL_DIR) clean
	# Build Keel (and its compiled vendored components, e.g. llhttp) WITH the
	# same MSan instrumentation Hull applies to every read-path TU it compiles
	# itself (mbedTLS / QuickJS / Lua / SQLite / sh_arena / ...). Keel v3 is now a
	# central Hull transport substrate - the server event loop AND the socket
	# provider the SMTP/HTTP clients drive - so leaving libkeel.a uninstrumented
	# blinds MSan to Keel's socket/TLS/stream code and yields boundary false
	# positives (a store to a getsockopt operand in uninstrumented code reads as
	# poisoned). MSan has no suppressions for use-of-uninitialized-value, so the
	# only correct fix is to instrument Keel, not to hide the report. The
	# sanitizer rides on CC so BOTH Keel's own TUs and its vendored llhttp are
	# instrumented (the compile rules are `$(CC) $(CFLAGS)` / `$(CC)
	# $(VENDOR_CFLAGS)`); Keel -> mbedTLS is then instrumented -> instrumented
	# (Hull compiles the mbedTLS objects under MSan below). WAMR stays the sole
	# uninstrumented substrate (handled via HL_MSAN); Keel does not call it. The
	# MSan runtime itself is linked by Hull's final test link.
	$(MAKE) -C $(KEEL_DIR) \
		CC="clang -g -fsanitize=memory,undefined -fno-omit-frame-pointer" \
		KEEL_TLS=mbedtls MBEDTLS_DIR=$(abspath $(MBEDTLS_DIR)) MBEDTLS_CONFIG_FILE=hull_config.h \
		KEEL_COMPRESS=miniz MINIZ_DIR=$(CURDIR)/$(MINIZ_DIR)
	$(MAKE) CC=clang MSAN=1 test

# ThreadSanitizer - validate the worker-pool / shared-state paths under a
# real race detector. Targeted at the suites that actually spin worker
# threads, rather than the whole test set, to keep the signal on the
# threading code and avoid TSan's cost on single-threaded suites:
#   - test_wasm           : WASM compute worker + the shared-segment vs
#                           in-flight-async-call path (cap/wasm.c +
#                           worker_wasm.c; home of the inflight_async fix)
#   - test_async_backend  : the Keel-backed thread-pool async backend
#   - test_async_backend_poll : the poll-based thread-pool async backend
# The db.async (worker_db.c) and gpu.async (worker_gpu.c) workers ride the
# same pool backends covered here; their cap-layer suites are
# single-threaded so they add no race coverage. TSAN=1 appends
# -fsanitize=thread to Hull's own TUs; vendor objects (WAMR, mbedTLS,
# keel.a) stay uninstrumented, which TSan tolerates.
#   - test_fs_resolve_parity : the fs resolver's component-swap RACE harness
#     (a swapper thread mutates the tree while the resolver runs). The only
#     shared memory is the atomic stop flag; the concurrency is filesystem-level
#     (mkdir/symlink/unlink vs openat resolution), which TSan tolerates. Proves
#     the resolver's containment holds under a real thread race.
TSAN_TESTS := test_vm_thread test_wasm test_async_backend test_async_backend_poll test_async_poll_oom test_fs_resolve_parity test_smtp_worker test_smtp_admit test_smtp_submit test_smtp_inflight test_smtp_async test_smtp_backend_poll test_smtp_saturation
tsan:
	$(MAKE) clean
	$(MAKE) TSAN=1 $(addprefix $(BUILDDIR)/,$(TSAN_TESTS))
	@for t in $(TSAN_TESTS); do \
		echo "── TSan: $$t ──"; \
		TSAN_OPTIONS="halt_on_error=1" $(BUILDDIR)/$$t || exit 1; \
	done

# ── TSan with the staged WAMR instrumented (WAMR patch 0003) ─────────
# The `tsan` target above leaves vendored WAMR uninstrumented, so a race INSIDE
# a WAMR patch is invisible to it. This target adds WAMR_TSAN=1 so the staged
# WAMR TUs (incl. wasm_memory.c: shared_heap_list + attached_count) are
# ThreadSanitizer-instrumented, then runs the 8-case shared-heap-destroy matrix
# (double-destroy / attach-vs-destroy / chain-unchain-vs-destroy / churn races).
# Kept SEPARATE from `tsan` so instrumenting WAMR does not change the worker-pool
# job's signal. Fails on any TSan report (halt_on_error=1) and asserts WAMR was
# actually instrumented (guards against a silent no-coverage run).
.PHONY: tsan-shared-heap
tsan-shared-heap:
	$(MAKE) clean
	$(MAKE) TSAN=1 WAMR_TSAN=1 $(BUILDDIR)/test_wasm_shared_heap_destroy \
		$(BUILDDIR)/test_wasm_guarded_subrange \
		$(BUILDDIR)/test_wasm_spans
	@nm $(BUILDDIR)/wamr_core/iwasm/common/wasm_memory.o 2>/dev/null | grep -q '__tsan' \
		|| { echo "FAIL: wasm_memory.o is NOT TSan-instrumented (WAMR_TSAN not applied)"; exit 1; }
	@echo "── TSan (WAMR-instrumented): shared-heap destroy 8-case matrix ──"
	TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" \
		$(BUILDDIR)/test_wasm_shared_heap_destroy
	@echo "── TSan (WAMR-instrumented): guarded-subrange access matrix (patch 0004) ──"
	TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" \
		$(BUILDDIR)/test_wasm_guarded_subrange
	@echo "── TSan (WAMR-instrumented): mapped-span attachment lifecycle ──"
	TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" \
		$(BUILDDIR)/test_wasm_spans

# ── Fuzzing (libFuzzer + ASan/UBSan) ────────────────────────────────
# Mirrors vendor/keel/fuzz. Requires clang with the libFuzzer runtime.
#   Linux: make fuzz CC=clang
#   macOS: make fuzz CC=/opt/homebrew/opt/llvm/bin/clang   (brew install llvm)
# NOTE: Apple's clang does NOT ship the libFuzzer runtime
# (libclang_rt.fuzzer_osx.a), so `make fuzz` with the default cc fails on macOS
# with "library '...fuzzer_osx.a' not found". Use a Homebrew LLVM clang there.
# Each harness compiles its parser sources fresh under the fuzzer
# instrumentation - these parsers are small and self-contained, so no
# libhull_platform.a link is needed. Keel already fuzzes the HTTP /
# multipart / websocket / response parsers in its own tree; these cover
# Hull's own untrusted-input parsers.
# _DEFAULT_SOURCE matches the main build (see the Linux CFLAGS block): under
# strict -std=c11, glibc hides getaddrinfo / struct addrinfo behind it, so the
# pg_conn.c-linking fuzzers (fuzz_pg_dsn, fuzz_pg_rewrite) fail to compile on
# Linux without it. Harmless on macOS.
FUZZ_CFLAGS := -std=c11 -g -O1 -fsanitize=fuzzer,address,undefined -D_DEFAULT_SOURCE \
               -fno-omit-frame-pointer -Iinclude -I$(SH_JSON_DIR) -I$(SH_ARENA_DIR)
FUZZ_TIME ?= 60

fuzz/fuzz_sh_json: fuzz/fuzz_sh_json.c $(SH_JSON_DIR)/sh_json.c $(SH_ARENA_DIR)/sh_arena.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

fuzz/fuzz_path_normalize: fuzz/fuzz_path_normalize.c $(SRCDIR)/hull/utils/path_normalize.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

fuzz/fuzz_mime_sniff: fuzz/fuzz_mime_sniff.c $(SRCDIR)/hull/cap/mime.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

# The declared-command policy (cap/exec.c): the validator over untrusted
# bytes (the broker reads them from the app) and the slot matcher every
# exec.run argument reaches. Pure C; fuzz_exec_stubs.c is its allocator.
fuzz/fuzz_exec_policy: fuzz/fuzz_exec_policy.c $(SRCDIR)/hull/cap/exec.c fuzz/fuzz_exec_stubs.c
	$(CC) $(FUZZ_CFLAGS) $(HL_KEEL_ALLOC_CFLAGS) -Ivendor/keel/include -o $@ $^

fuzz/fuzz_exec_slot: fuzz/fuzz_exec_slot.c $(SRCDIR)/hull/cap/exec.c fuzz/fuzz_exec_stubs.c
	$(CC) $(FUZZ_CFLAGS) $(HL_KEEL_ALLOC_CFLAGS) -Ivendor/keel/include -o $@ $^

# The broker's handling of the frames the server sends (RUN / KILL / CREDIT /
# STDIN), driving a real broker: HULL_FUZZ_HULL names the hull to run (an ASan
# build finds more). Not in `fuzz` / `fuzz-run`: it needs a built hull and a
# host where the broker runs; the exec-broker CI jobs run fuzz-exec-frames.
fuzz/fuzz_exec_frames: fuzz/fuzz_exec_frames.c $(SRCDIR)/hull/cap/exec.c fuzz/fuzz_exec_stubs.c
	$(CC) $(FUZZ_CFLAGS) $(HL_KEEL_ALLOC_CFLAGS) -Ivendor/keel/include -o $@ $^

FUZZ_EXEC_HULL ?= $(BUILDDIR)/hull
.PHONY: fuzz-exec-frames
fuzz-exec-frames: fuzz/fuzz_exec_frames
	HULL_FUZZ_HULL=$(FUZZ_EXEC_HULL) ./fuzz/fuzz_exec_frames \
	    fuzz/corpus_exec_frames/ -max_total_time=$(FUZZ_TIME) -timeout=60

# Host-allowlist matcher: glob + CIDR parsing over attacker-influenced patterns
# and hosts (roadmap §2.2 dynamic DB connections).
fuzz/fuzz_host_match: fuzz/fuzz_host_match.c $(SRCDIR)/hull/utils/host_match.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

# net.unix_socket.paths (hull/net/unix-socket): the entry rules and the wildcard matcher that
# decides which manifest entry admits the socket an app names.
fuzz/fuzz_unix_match: fuzz/fuzz_unix_match.c $(SRCDIR)/hull/shared/unix_path.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

# The C codecs (utils/hex, utils/base64): strict decoding over untrusted text,
# asserting canonical re-encoding and byte round trips, not just no-crash.
fuzz/fuzz_encoding: fuzz/fuzz_encoding.c $(SRCDIR)/hull/utils/hex.c $(SRCDIR)/hull/utils/base64.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

# Valkey/Redis RESP2/3 reply parser: the untrusted-server codec.
fuzz/fuzz_respwire: fuzz/fuzz_respwire.c $(SRCDIR)/hull/cap/respwire.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

# Valkey/Redis DSN parser: percent-decoding + bounded field splitting over a
# user-supplied connection string. -DHL_VALKEY_NO_TLS keeps the TLS
# transport out so the pure-parser fuzzer needs no Keel/mbedTLS.
fuzz/fuzz_valkey_dsn: fuzz/fuzz_valkey_dsn.c $(SRCDIR)/hull/cap/valkey_conn.c $(SRCDIR)/hull/utils/hex.c $(SRCDIR)/hull/cap/respwire.c $(SRCDIR)/hull/utils/alloc.c $(SH_ARENA_DIR)/sh_arena.c
	$(CC) $(FUZZ_CFLAGS) $(HL_KEEL_ALLOC_CFLAGS) -Ivendor/keel/include -DHL_VALKEY_NO_TLS -o $@ $^

# PostgreSQL wire-protocol reader: the untrusted-server parser (§1).
fuzz/fuzz_pgwire: fuzz/fuzz_pgwire.c $(SRCDIR)/hull/cap/pgwire.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

# PostgreSQL DSN parser: percent-decoding + bounded field splitting (§1).
# HL_PG_NO_SCRAM keeps the pure-parser fuzzers free of the cap/crypto (mbedTLS)
# dependency that SCRAM adds to pg_conn.c; HL_PG_NO_TLS does the same for the
# Keel-backed TLS transport.
fuzz/fuzz_pg_dsn: fuzz/fuzz_pg_dsn.c $(SRCDIR)/hull/cap/pg_conn.c $(SRCDIR)/hull/utils/hex.c $(SRCDIR)/hull/cap/pgwire.c
	$(CC) $(FUZZ_CFLAGS) -DHL_PG_NO_SCRAM -DHL_PG_NO_TLS -o $@ $^

# PostgreSQL placeholder rewriter: quote/comment-aware SQL scan.
fuzz/fuzz_pg_rewrite: fuzz/fuzz_pg_rewrite.c $(SRCDIR)/hull/cap/pg_conn.c $(SRCDIR)/hull/utils/hex.c $(SRCDIR)/hull/cap/pgwire.c
	$(CC) $(FUZZ_CFLAGS) -DHL_PG_NO_SCRAM -DHL_PG_NO_TLS -o $@ $^

# MySQL/MariaDB wire reader (cap/mysqlwire.c, §2.10). Pure codec.
fuzz/fuzz_mysqlwire: fuzz/fuzz_mysqlwire.c $(SRCDIR)/hull/cap/mysqlwire.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^

# Message-level wire fuzzers (audit 44): the real Postgres / MySQL connection
# layers (startup + SCRAM / auth exchange, RowDescription / DataRow / column
# definitions / text + binary rows, ErrorResponse fields, CommandComplete)
# over a fake transport that serves the input (fuzz_db_wire_stubs.c, which
# also stands in for the budget, the crypto and the TLS client, so neither
# links Keel nor mbedTLS). fuzz_meter_stubs.c: the excluded-wait brackets.
FUZZ_DB_WIRE_STUBS := fuzz/fuzz_db_wire_stubs.c fuzz/fuzz_meter_stubs.c
fuzz/fuzz_pg_msg: fuzz/fuzz_pg_msg.c $(FUZZ_DB_WIRE_STUBS) fuzz/fuzz_db_wire_stubs.h $(SRCDIR)/hull/cap/pg_conn.c $(SRCDIR)/hull/cap/pgwire.c $(SRCDIR)/hull/utils/base64.c
	$(CC) $(FUZZ_CFLAGS) -DHL_ENABLE_POSTGRES -Ifuzz -I$(VENDDIR) -o $@ fuzz/fuzz_pg_msg.c $(FUZZ_DB_WIRE_STUBS) $(SRCDIR)/hull/cap/pg_conn.c $(SRCDIR)/hull/cap/pgwire.c $(SRCDIR)/hull/utils/base64.c

fuzz/fuzz_mysql_rows: fuzz/fuzz_mysql_rows.c $(FUZZ_DB_WIRE_STUBS) fuzz/fuzz_db_wire_stubs.h $(SRCDIR)/hull/cap/mysql_conn.c $(SRCDIR)/hull/cap/mysqlwire.c $(SRCDIR)/hull/utils/hex.c $(VENDDIR)/log.c/log.c
	$(CC) $(FUZZ_CFLAGS) -DHL_ENABLE_MYSQL -Ifuzz -I$(VENDDIR) -I$(VENDDIR)/log.c -o $@ fuzz/fuzz_mysql_rows.c $(FUZZ_DB_WIRE_STUBS) $(SRCDIR)/hull/cap/mysql_conn.c $(SRCDIR)/hull/cap/mysqlwire.c $(SRCDIR)/hull/utils/hex.c $(VENDDIR)/log.c/log.c

# MySQL/MariaDB DSN parser (cap/mysql_conn.c). HL_MY_NO_AUTH strips the
# native_password scramble so the parser fuzzer stays free of cap/crypto.
fuzz/fuzz_mysql_dsn: fuzz/fuzz_mysql_dsn.c $(SRCDIR)/hull/cap/mysql_conn.c $(SRCDIR)/hull/utils/hex.c
	$(CC) $(FUZZ_CFLAGS) -DHL_MY_NO_AUTH -o $@ $^

# SQL-text classifiers (audits 10 / 12 / 25): the transaction-statement reader
# (cap/db_sql_kw.h, header-only, both comment rules), the DuckDB dynamic-SQL
# refusal and the _hull_* namespace check (cap/db_common.c). Metamorphic
# oracles over raw text plus a construct mode whose Postgres-lexer meaning is
# known (a dynamic call must be reported; COMMIT/ROLLBACK + a second statement
# must not read as COMMIT/ROLLBACK). HL_ENABLE_DB compiles db_common.c's body.
fuzz/fuzz_sql_kw: fuzz/fuzz_sql_kw.c $(SRCDIR)/hull/cap/db_common.c \
                  $(SRCDIR)/hull/cap/db_session_sql.c
	$(CC) $(FUZZ_CFLAGS) -DHL_ENABLE_DB -o $@ $^

# Log-record escaping (shared/cli_log.c, audit 27): every record both log
# callbacks write goes through hl_log_escape_line, so app text cannot forge a
# line. Oracles: exact-size buffers, no raw CR / LF, whole-token truncation.
fuzz/fuzz_log_escape: fuzz/fuzz_log_escape.c $(SRCDIR)/hull/shared/cli_log.c $(VENDDIR)/log.c/log.c
	$(CC) $(FUZZ_CFLAGS) -I$(VENDDIR)/log.c -o $@ $^

# Outbound-HTTP text guards in cap/http.c (audits 17 / 22 / 23 / 26): URL
# redaction for the audit log, reserved request headers, method tokens and the
# cross-origin redirect-safe header list, each against a reference. Keel's
# url.c is linked for real (the oracle compares with its parse); the request
# functions are stubbed in the harness, so no Keel client / mbedTLS link.
fuzz/fuzz_http_guard: fuzz/fuzz_http_guard.c fuzz/fuzz_http_guard_stubs.c fuzz/fuzz_meter_stubs.c $(SRCDIR)/hull/cap/http.c $(SRCDIR)/hull/cap/audit.c $(SRCDIR)/hull/utils/alloc.c $(SRCDIR)/hull/utils/host_match.c $(SRCDIR)/hull/shared/http_unix.c $(SRCDIR)/hull/shared/unix_path.c $(SRCDIR)/hull/shared/secret_env.c $(VENDDIR)/sh_seal_arena/sh_seal_arena.c $(SH_JSON_DIR)/sh_json.c $(SH_ARENA_DIR)/sh_arena.c $(VENDDIR)/log.c/log.c vendor/keel/src/url.c vendor/keel/src/kl_cstr.c
	$(CC) $(FUZZ_CFLAGS) $(HL_KEEL_ALLOC_CFLAGS) -Ivendor/keel/include -Ivendor/keel/src -I$(VENDDIR)/log.c -I$(VENDDIR)/sh_seal_arena -o $@ $^

# DSN redaction for error messages (cap/db_select.c, audits 9 / 10): the
# password marker must never survive; bounds and truncation are checked at
# every output size. HL_ENABLE_DB with no backend compiles db_select.c with an
# empty registry, so nothing beyond the TU links.
fuzz/fuzz_dsn_redact: fuzz/fuzz_dsn_redact.c $(SRCDIR)/hull/cap/db_select.c
	$(CC) $(FUZZ_CFLAGS) -DHL_ENABLE_DB -o $@ $^

# MySQL statement classifiers (cap/db_mysql.c, audits 9 / 10 / 12): the
# one-statement scanner and the ROLLBACK the backend answers unsent. They are
# static, so the harness includes the backend TU; the wire client it calls is
# stubbed (fuzz_mysql_stmt_stubs.c, never reached), keeping cap/crypto and Keel
# out of the link.
fuzz/fuzz_mysql_stmt: fuzz/fuzz_mysql_stmt.c fuzz/fuzz_mysql_stmt_stubs.c $(SRCDIR)/hull/cap/db_mysql.c $(SRCDIR)/hull/cap/db_session_sql.c $(VENDDIR)/log.c/log.c
	$(CC) $(FUZZ_CFLAGS) -DHL_ENABLE_DB -DHL_ENABLE_MYSQL -I$(VENDDIR)/log.c -o $@ fuzz/fuzz_mysql_stmt.c fuzz/fuzz_mysql_stmt_stubs.c $(SRCDIR)/hull/cap/db_session_sql.c $(VENDDIR)/log.c/log.c

# Mapped-span guest SDK math (templates/hull_span.h): the attacker-controlled
# span-metadata decode + window-read offset arithmetic. Header-only (freestanding
# SDK), so no Hull link deps -- just -Itemplates.
fuzz/fuzz_span_sdk: fuzz/fuzz_span_sdk.c
	$(CC) $(FUZZ_CFLAGS) -Itemplates -o $@ $^

# Mapped-WINDOW geometry math (hl_cap_fs_mmap_window_geometry): page-align + EOF
# clamp + overflow-safe rounding. The fuzzed function is a pure arithmetic leaf,
# but cap/fs.c as a whole pulls alloc + audit (sh_json), the descriptor-relative
# resolver (cap/fs_resolve.c) and the authorization policy (cap/fs_policy.c, since
# read/write/mmap select through it); link that small chain so the fuzzer resolves
# without dragging in Keel.
#
# shared/host.c joined the chain when the windowed mmap started asking
# hl_host_is_windows() for the mapping granularity (Windows maps views at the
# 64 KiB allocation granularity, not the page size). It is a libc-only leaf, so
# it costs the fuzzer nothing and keeps the "no Keel" property intact.
#
# cap/db_live_files.c (audit 33) is the registry fs.c asks before it truncates,
# replaces or deletes a file: a libc + pthread leaf, so the same holds.
fuzz/fuzz_span_window: fuzz/fuzz_span_window.c fuzz/fuzz_meter_stubs.c $(SRCDIR)/hull/cap/fs.c $(SRCDIR)/hull/cap/db_live_files.c $(SRCDIR)/hull/cap/fs_resolve.c $(SRCDIR)/hull/cap/fs_policy.c $(SRCDIR)/hull/cap/audit.c $(SRCDIR)/hull/utils/alloc.c $(SRCDIR)/hull/shared/host.c $(SH_JSON_DIR)/sh_json.c $(SH_ARENA_DIR)/sh_arena.c $(VENDDIR)/sh_seal_arena/sh_seal_arena.c
	$(CC) $(FUZZ_CFLAGS) $(HL_KEEL_ALLOC_CFLAGS) -Ivendor/keel/include -I$(VENDDIR)/sh_seal_arena -o $@ $^

# hull.source.lua parser: adversarial bytes -> lua.parse() over a bounded lua_State.
# Instruments the vendored Lua VM (excluding the standalone lua.c/luac.c mains) so
# ASan/UBSan cover the whole parse path. Unlike the pure-C codec fuzzers this drives a
# lua_State and must run from the repo root (package.path resolves stdlib/cli/lua).
LUA_FUZZ_SRCS := $(filter-out vendor/lua/lua.c vendor/lua/luac.c,$(wildcard vendor/lua/*.c))
fuzz/fuzz_lua_source: fuzz/fuzz_lua_source.c $(LUA_FUZZ_SRCS)
	$(CC) $(FUZZ_CFLAGS) -Ivendor/lua -o $@ $^ -lm

# hull.ssh protocol stack: adversarial peer bytes -> every hull.ssh parser, and a whole
# scripted connection (handshake, auth, exec, sftp). Same instrumented Lua VM as above;
# the targets and the oracle live in fuzz/ssh_driver.lua, loaded from the repo root.
# Seeds: fuzz/corpus_ssh/, regenerated by fuzz/gen_ssh_corpus.lua.
fuzz/fuzz_ssh: fuzz/fuzz_ssh.c fuzz/ssh_driver.lua $(LUA_FUZZ_SRCS)
	$(CC) $(FUZZ_CFLAGS) -Ivendor/lua -o $@ fuzz/fuzz_ssh.c $(LUA_FUZZ_SRCS) -lm

# Stage the FULL repo .lua corpus (deterministically, path-mangled names) + the small
# checked-in seed into a temp dir at run time -- no duplicated snapshot committed.
build/fuzz-corpus/lua_source: fuzz/corpus_lua_source
	@mkdir -p $@
	@cp fuzz/corpus_lua_source/* $@/ 2>/dev/null || true
	@find stdlib/lua stdlib/cli/lua examples tests/fixtures -name '*.lua' 2>/dev/null | \
	  while read f; do cp "$$f" "$@/$$(printf '%s' "$$f" | tr '/.' '__')"; done
.PHONY: fuzz-lua-source
fuzz-lua-source: fuzz/fuzz_lua_source build/fuzz-corpus/lua_source
	./fuzz/fuzz_lua_source build/fuzz-corpus/lua_source/ -dict=fuzz/lua_source.dict -max_len=16384 -max_total_time=$(FUZZ_TIME)

# hull:source:parser (JS): adversarial bytes -> parse() through the restricted QuickJS session,
# via the TEST-ONLY compact entry hull:source:tests:fuzz_parse (in the test cli-js registry, not
# the shipped one). Sanitizer SPLIT (the vendored-QuickJS exception): the harness + js_session.c
# + the generated registry .c get fuzzer,address,undefined (Hull-owned); the vendored QuickJS TUs
# get fuzzer-no-link,address WITHOUT UBSan (its "technically-UB-but-works" function-pointer casts
# would otherwise trip -fsanitize=undefined) while keeping libFuzzer coverage + ASan; the final
# link is fuzzer,address,undefined. Design: docs/js_source_fuzz_design.md.
QJS_FUZZ_DIR  := $(BUILDDIR)/fuzz-qjs
QJS_FUZZ_OBJS := $(patsubst $(QJS_DIR)/%.c,$(QJS_FUZZ_DIR)/qjs_%.o,$(QJS_SRCS))
$(QJS_FUZZ_DIR):
	@mkdir -p $@
$(QJS_FUZZ_DIR)/qjs_%.o: $(QJS_DIR)/%.c | $(QJS_FUZZ_DIR)
	$(CC) -std=gnu11 -O1 -g -w -fsanitize=fuzzer-no-link,address -fno-omit-frame-pointer \
	      -DCONFIG_VERSION=\"$(QJS_VERSION)\" -D_GNU_SOURCE -fwrapv -I$(QJS_DIR) -c -o $@ $<

fuzz/fuzz_js_source: fuzz/fuzz_js_source.c $(SRCDIR)/hull/frontend/js_session.c $(STDLIB_JS_CLI_TEST_REGISTRY_C) $(QJS_FUZZ_OBJS)
	$(CC) $(FUZZ_CFLAGS) -Ivendor/quickjs -Ibuild -o $@ \
	      fuzz/fuzz_js_source.c $(SRCDIR)/hull/frontend/js_session.c $(STDLIB_JS_CLI_TEST_REGISTRY_C) \
	      $(QJS_FUZZ_OBJS) -lm -lpthread

# Stage the FULL repo .js/.mjs/.cjs corpus (deterministic, path-mangled names) + the small
# checked-in adversarial seed into a temp dir at run time -- no duplicated snapshot committed.
# Guest log-message escaping (cap/wasm_log.c, audit 26): a guest's
# HL_WASM_OP_LOG text cannot write a log line of its own. Oracles: exact-size
# buffers, no raw controls, whole-token truncation ending "...". The escaper is
# its own leaf TU, so no WAMR links.
fuzz/fuzz_wasm_log_escape: fuzz/fuzz_wasm_log_escape.c $(SRCDIR)/hull/cap/wasm_log.c
	$(CC) $(FUZZ_CFLAGS) -DHL_ENABLE_WASM -o $@ $^

# Embedded-migration filter (migrate.c, audits 25 / 27): only top-level
# migrations/<name>.sql run in a built binary. Oracle: an independent
# reference. The rest of migrate.c's references (DB layer, crypto, VFS) are
# stubbed in fuzz_migrate_name_stubs.c, never reached.
fuzz/fuzz_migrate_name: fuzz/fuzz_migrate_name.c fuzz/fuzz_migrate_name_stubs.c $(SRCDIR)/hull/migrate.c $(VENDDIR)/log.c/log.c
	$(CC) $(FUZZ_CFLAGS) -DHL_ENABLE_DB -I$(SRCDIR)/hull $(HL_KEEL_ALLOC_CFLAGS) -Ivendor/keel/include -I$(VENDDIR)/log.c -o $@ $^
# The build plugin channel's value encoding (shared/plain_value.c): the bytes
# a plugin process sends its host. Oracles: no read outside the buffer, an
# accepted value is canonical (re-written byte for byte), a truncated one is
# refused.
fuzz/fuzz_plain_value: fuzz/fuzz_plain_value.c $(SRCDIR)/hull/shared/plain_value.c
	$(CC) $(FUZZ_CFLAGS) -o $@ $^
build/fuzz-corpus/js_source: fuzz/corpus_js_source
	@mkdir -p $@
	@cp fuzz/corpus_js_source/* $@/ 2>/dev/null || true
	@find stdlib/js stdlib/cli/js examples tests/fixtures \( -name '*.js' -o -name '*.mjs' -o -name '*.cjs' \) 2>/dev/null | \
	  while read f; do cp "$$f" "$@/$$(printf '%s' "$$f" | tr '/.' '__')"; done
.PHONY: fuzz-js-source
fuzz-js-source: fuzz/fuzz_js_source build/fuzz-corpus/js_source
	./fuzz/fuzz_js_source build/fuzz-corpus/js_source/ -dict=fuzz/js_source.dict -max_len=16384 -max_total_time=$(FUZZ_TIME)

fuzz: fuzz/fuzz_sh_json fuzz/fuzz_path_normalize fuzz/fuzz_mime_sniff fuzz/fuzz_host_match fuzz/fuzz_encoding fuzz/fuzz_pgwire fuzz/fuzz_pg_dsn fuzz/fuzz_pg_rewrite fuzz/fuzz_mysqlwire fuzz/fuzz_mysql_dsn fuzz/fuzz_respwire fuzz/fuzz_valkey_dsn fuzz/fuzz_span_sdk fuzz/fuzz_span_window fuzz/fuzz_lua_source fuzz/fuzz_js_source fuzz/fuzz_ssh \
      fuzz/fuzz_log_escape fuzz/fuzz_http_guard fuzz/fuzz_sql_kw fuzz/fuzz_dsn_redact fuzz/fuzz_mysql_stmt \
      fuzz/fuzz_wasm_log_escape fuzz/fuzz_migrate_name fuzz/fuzz_pg_msg fuzz/fuzz_mysql_rows \
      fuzz/fuzz_plain_value fuzz/fuzz_exec_policy fuzz/fuzz_exec_slot fuzz/fuzz_unix_match

# Time-boxed run over the seed corpora (what CI runs). FUZZ_TIME overrides.
fuzz-run: fuzz
	./fuzz/fuzz_sh_json fuzz/corpus_sh_json/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_path_normalize fuzz/corpus_path_normalize/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_mime_sniff fuzz/corpus_mime_sniff/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_host_match fuzz/corpus_host_match/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_encoding fuzz/corpus_encoding/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_ssh fuzz/corpus_ssh/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_pgwire fuzz/corpus_pgwire/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_pg_dsn fuzz/corpus_pg_dsn/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_pg_rewrite fuzz/corpus_pg_rewrite/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_mysqlwire fuzz/corpus_mysqlwire/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_mysql_dsn fuzz/corpus_mysql_dsn/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_respwire fuzz/corpus_respwire/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_valkey_dsn fuzz/corpus_valkey_dsn/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_span_sdk fuzz/corpus_span_sdk/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_span_window fuzz/corpus_span_window/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_log_escape fuzz/corpus_log_escape/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_http_guard fuzz/corpus_http_guard/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_sql_kw fuzz/corpus_sql_kw/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_dsn_redact fuzz/corpus_dsn_redact/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_mysql_stmt fuzz/corpus_mysql_stmt/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_pg_msg fuzz/corpus_pg_msg/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_mysql_rows fuzz/corpus_mysql_rows/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_wasm_log_escape fuzz/corpus_wasm_log_escape/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_migrate_name fuzz/corpus_migrate_name/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_plain_value fuzz/corpus_plain_value/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_exec_policy fuzz/corpus_exec_policy/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_exec_slot fuzz/corpus_exec_slot/ -max_total_time=$(FUZZ_TIME)
	./fuzz/fuzz_unix_match fuzz/corpus_unix_match/ -max_total_time=$(FUZZ_TIME)
	$(MAKE) fuzz-lua-source FUZZ_TIME=$(FUZZ_TIME)   # stages the full .lua corpus first
	$(MAKE) fuzz-js-source FUZZ_TIME=$(FUZZ_TIME)    # stages the full .js corpus first

# ── E2E tests ──────────────────────────────────────────────────────

e2e: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e.sh

e2e-build:
	sh tests/e2e_build.sh

# Tool commands escape control bytes from the tree they read (audit 33):
# verify / inspect / deploy / modules / check / analyze / compute / eject.
.PHONY: e2e-tool-escape
e2e-tool-escape: $(BUILDDIR)/hull
	sh tests/e2e_tool_escape.sh

e2e-http: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_http.sh

# Runtime slim invariant: a produced single-runtime app drops the other
# interpreter (0 QuickJS in a lua app, 0 Lua VM in a js app). Locks the
# runtime-feature win against regression.
.PHONY: e2e-feature-runtime
e2e-feature-runtime: $(BUILDDIR)/hull
	sh tests/e2e_feature_runtime.sh

.PHONY: e2e-feature-wasm
e2e-feature-wasm: $(BUILDDIR)/hull
	sh tests/e2e_feature_wasm.sh

.PHONY: e2e-feature-sqlite
e2e-feature-sqlite: $(BUILDDIR)/hull
	sh tests/e2e_feature_sqlite.sh

.PHONY: e2e-feature-image
e2e-feature-image: $(BUILDDIR)/hull
	sh tests/e2e_feature_image.sh

.PHONY: e2e-feature-tls
e2e-feature-tls: $(BUILDDIR)/hull
	sh tests/e2e_feature_tls.sh

e2e-multipart: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_multipart.sh

e2e-attachment: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_attachment.sh

e2e-text-storage: $(BUILDDIR)/hull
	sh tests/e2e_text_storage.sh

e2e-blob: $(BUILDDIR)/hull
	sh tests/e2e_blob.sh

e2e-jobs: $(BUILDDIR)/hull
	sh tests/e2e_jobs.sh

e2e-test-cli: $(BUILDDIR)/hull
	sh tests/e2e_test_cli.sh

# `hull test` / `hull agent test` load hull/gpu (cap/gpu_setup.c). Rebuilds
# build/ with HL_ENABLE_GPU=1 (needs `make fetch-wgpu`); on a host with a GPU,
# HULL_E2E_REQUIRE_GPU=1 makes "no device" a failure.
.PHONY: e2e-gpu-hull-test
e2e-gpu-hull-test:
	sh tests/e2e_gpu_hull_test.sh

e2e-test-harness: $(BUILDDIR)/hull
	sh tests/e2e_test_harness.sh

e2e-named-connections: $(BUILDDIR)/hull
	sh tests/e2e_named_connections.sh

e2e-db-internal: $(BUILDDIR)/hull
	sh tests/e2e_db_internal.sh

e2e-internal-db: $(BUILDDIR)/hull
	sh tests/e2e_internal_db.sh

e2e-http-redirect: $(BUILDDIR)/hull
	sh tests/e2e_http_redirect.sh

e2e-http-timeout: $(BUILDDIR)/hull
	sh tests/e2e_http_timeout.sh

e2e-refusal-codes: $(BUILDDIR)/hull
	sh tests/e2e_refusal_codes.sh

# A host manifest.hosts does not admit is refused with the code "denied",
# naming the host and an unset "$VAR" entry, not a network failure's message
# (platform gap 3): http.fetch, sync http.get, ws.connect. Both runtimes.
.PHONY: e2e-host-denied
e2e-host-denied: $(BUILDDIR)/hull
	sh tests/e2e_host_denied.sh

# log.record writes one bare JSON object per line on stderr, parseable by
# python3 json whatever control bytes or invalid UTF-8 the values hold;
# -l warn hides it as it hides log.info. Both runtimes, app.main + a handler.
.PHONY: e2e-log-record
e2e-log-record: $(BUILDDIR)/hull
	sh tests/e2e_log_record.sh

# A "host:port" manifest.hosts entry admits that port only (#1227): the
# app reaches its own server through it, and the same host on another port
# is refused coded denied (http.fetch, sync http.get, ws.connect); a
# malformed port refuses the app at load. Both runtimes.
.PHONY: e2e-host-port e2e-http-unix
e2e-host-port: $(BUILDDIR)/hull
	sh tests/e2e_host_port.sh

e2e-http-unix: $(BUILDDIR)/hull
	sh tests/e2e_http_unix.sh

# hull/net/unix-socket: one exchange over a declared Unix-domain socket (wildcard,
# @state/, app-relative), the denied / too_large / timeout / connect_failed
# outcomes and the load-time refusals. Both runtimes, sandboxed.
.PHONY: e2e-unix-exchange
e2e-unix-exchange: $(BUILDDIR)/hull
	sh tests/e2e_unix_exchange.sh

# hull/exec PR 1 (docs/design/exec_broker.md): the manifest's exec section,
# the argument matcher and the hull test stubs, both runtimes.
.PHONY: e2e-exec
e2e-exec: $(BUILDDIR)/hull
	sh tests/e2e_exec.sh

# The command broker on Linux (tests/e2e_exec_broker.sh): needs a build made
# with `make HL_EXEC_TEST_HOOKS=1`; skips on another host or build.
.PHONY: e2e-exec-broker
e2e-exec-broker: $(BUILDDIR)/hull
	sh tests/e2e_exec_broker.sh

# The command broker on macOS (tests/e2e_exec_broker_macos.sh): the Seatbelt
# backend; needs `make HL_EXEC_TEST_HOOKS=1` too; skips on another host.
.PHONY: e2e-exec-broker-macos
e2e-exec-broker-macos: $(BUILDDIR)/hull
	sh tests/e2e_exec_broker_macos.sh

# exec.run's pipe handling and exec.stream, both runtimes, through the real
# broker (tests/e2e_exec_stream.sh): needs `make HL_EXEC_TEST_HOOKS=1`.
.PHONY: e2e-exec-stream
e2e-exec-stream: $(BUILDDIR)/hull
	sh tests/e2e_exec_stream.sh

# http-client's async.stream + hull/sse-client, both runtimes: a response
# handed over as it arrives, its timeouts, buffer and size caps, close, a
# denied host, and a stream awaited inside a request handler.
.PHONY: e2e-http-stream
e2e-http-stream: $(BUILDDIR)/hull
	sh tests/e2e_http_stream.sh

# Who may write a kept response from outside its request (Keel's authority
# contract, include/hull/net_life.h). Both runtimes.
.PHONY: e2e-res-authority
e2e-res-authority: $(BUILDDIR)/hull
	sh tests/e2e_res_authority.sh

e2e-timers: $(BUILDDIR)/hull
	sh tests/e2e_timers.sh

# Per-request wall budget (audit convergence §6.2): a spinning handler gets
# 503 at its deadline (10 s default, manifest limits.request_ms, --max-run-ms),
# /ping is served meanwhile, a parked handler is not charged its wait, and a
# spinning timer is stopped by the callback deadline.
.PHONY: e2e-request-deadline
e2e-request-deadline: $(BUILDDIR)/hull
	sh tests/e2e_request_deadline.sh

# A blocking native call ends by its run's deadline (audit convergence §6.2,
# phase-2 confirming audit M1 / M2): a sync http.get to a slow upstream and a
# sync compute.call of a never-returning guest end at limits.request_ms, a
# /ping is served meanwhile, and guest time is charged to the budget.
.PHONY: e2e-convergence-deadline
e2e-convergence-deadline: $(BUILDDIR)/hull
	sh tests/e2e_convergence_deadline.sh

# Shutdown with work in flight (audit 14 G1 / audit 15): SIGTERM over HTTP and
# HTTPS with a parked handler, a detached fetch and an open WebSocket, and an
# app.main that leaves unawaited work - each must exit 0.
.PHONY: e2e-teardown
e2e-teardown: $(BUILDDIR)/hull
	sh tests/e2e_teardown.sh

# A WebSocket the app closes itself (conn:close() from on_open / on_message)
# still runs its on_close and leaves the registry (audit 44 M5). Both runtimes.
.PHONY: e2e-ws-close
e2e-ws-close: $(BUILDDIR)/hull
	sh tests/e2e_ws_close.sh

# --vm-thread (cap/vm_thread.h, audit convergence §6.3 phase 1): a run stuck
# in a native call past its deadline is answered 503, new connections are
# refused 503 meanwhile, the server serves again once the call returns, and
# the hard ceiling exits the process (status 75). Both runtimes.
.PHONY: e2e-vm-thread e2e-vm-thread-all
e2e-vm-thread: $(BUILDDIR)/hull
	sh tests/e2e_vm_thread.sh

# The existing server suites again with every server's entries on the VM
# thread (HULL_VM_THREAD=1 is --vm-thread for the whole environment).
VM_THREAD_ALL_SUITES := e2e-examples e2e-http e2e-js-runs e2e-timers \
	e2e-teardown e2e-cli e2e-multipart e2e-refusal-codes e2e-http-timeout \
	e2e-http-stream e2e-res-authority
# The suites run one after another (-j1) whatever -j the caller gave: several
# listen on fixed ports that overlap (e2e_examples counts up from 19870, which
# e2e_http_timeout's 19894 falls inside), and run in parallel one suite's
# requests reached another's server ("Not Found", "server did not start").
e2e-vm-thread-all: $(BUILDDIR)/hull
	HULL_VM_THREAD=1 $(MAKE) -j1 --no-print-directory $(VM_THREAD_ALL_SUITES)
# A run is answered with its own outcome: 503 for its time limit, whichever
# continuation finishes it and whatever ran meanwhile (review F2).
.PHONY: e2e-hold-outcome
e2e-hold-outcome: $(BUILDDIR)/hull
	sh tests/e2e_hold_outcome.sh
# A finished response is completed at the exit of its entry, not left to its
# deadline: before a blocking next entry, a --vm-thread ceiling exit, and a
# SIGTERM with drain 0 (D1a "Release", F1). Needs HULL_TEST_NATIVE_SLEEP.
.PHONY: e2e-entry-exit
e2e-entry-exit: $(BUILDDIR)/hull
	sh tests/e2e_entry_exit.sh
# Every request is reclaimed: live request objects return to what the asking
# request holds (hull._testLifecycleStats, HULL_TEST_LIFECYCLE=1).
.PHONY: e2e-lifecycle
e2e-lifecycle: $(BUILDDIR)/hull
	sh tests/e2e_lifecycle.sh
# The ownership record in a release build: a refused op, an undriven run.
.PHONY: e2e-owner-release
e2e-owner-release: $(BUILDDIR)/hull
	sh tests/e2e_owner_release.sh
# What follows each ownership event: more waits, the next request on the
# connection, the lifecycle after hang-ups; no release guard may fire.
.PHONY: e2e-owner-followon
e2e-owner-followon: $(BUILDDIR)/hull
	sh tests/e2e_owner_followon.sh
# Outcomes at the record's edges: a read left parked when the body ends in
# the answer's parse, a run's first trip cause, teardown under the hold.
.PHONY: e2e-owner-events
e2e-owner-events: $(BUILDDIR)/hull
	sh tests/e2e_owner_events.sh
# Who had each response's connection, transition by transition; needs a
# strict build (make EXTRA_CFLAGS=-DHL_OWNER_STRICT), else it skips.
.PHONY: e2e-owner-trace
e2e-owner-trace: $(BUILDDIR)/hull
	RT="$(if $(filter lua js,$(RUNTIME)),$(RUNTIME),lua js)" sh tests/e2e_owner_trace.sh
# Request concurrency caps (audit convergence §6.4): a client's 9th request in
# flight gets 429 while other clients are served, a route limit answers 503,
# a spoofed X-Forwarded-For does not pick the key, --max-requests-per-ip.
.PHONY: e2e-concurrency
e2e-concurrency: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_concurrency.sh

# A database file SQLite holds open is not truncated, replaced or removed
# through the fs capability (audit 33): compute.stream's file output and an
# fs.write through a symlink into the -shm killed the process with SIGBUS.
# A built binary runs only its embedded entry and keeps its working directory as
# the app root (audit 40): a symlinked app.lua / app.js beside it is ignored.
.PHONY: e2e-embedded-entry
e2e-embedded-entry: $(BUILDDIR)/hull
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_embedded_entry.sh

.PHONY: e2e-db-live-files
e2e-db-live-files: $(BUILDDIR)/hull
	sh tests/e2e_db_live_files.sh

e2e-js-runs: $(BUILDDIR)/hull
	sh tests/e2e_js_runs.sh

e2e-manifest-isolation: $(BUILDDIR)/hull
	sh tests/e2e_manifest_isolation.sh

# hull manifest / modules list / modules analyze / check on a Lua, a JS and a
# TypeScript app (tests/e2e_manifest_readers.sh).
.PHONY: e2e-manifest-readers e2e-deploy
e2e-manifest-readers: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_manifest_readers.sh

# hull deploy's three targets and hull agent deploy (tests/e2e_deploy.sh).
e2e-deploy: $(BUILDDIR)/hull
	sh tests/e2e_deploy.sh

e2e-dynamic-connections: $(BUILDDIR)/hull
	sh tests/e2e_dynamic_connections.sh

e2e-hypermedia-photos-upload: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_hypermedia_photos_upload.sh

# Browser-driven E2E for HTMX example apps (chromium via Playwright).
# Catches things curl misses: CSS actually applies, htmx swaps fire,
# widget JS runs under the strict CSP preset. Skips cleanly when
# node/npm are absent so the target is safe to wire into CI.
# First run downloads ~150 MB into tests/.playwright/ (gitignored).
e2e-htmx-playwright: $(BUILDDIR)/hull
	sh tests/e2e_htmx_playwright.sh

# Same suite, but against `hull build` standalone binaries instead
# of `hull <app.lua>` (dev mode). Exercises the embedded-VFS code
# path - static files, templates, migrations, stdlib widget assets
# all loaded from the binary, not the filesystem. Needs hull built
# with EMBED_PLATFORM=1 (the make-rule below ensures it).
# A hull with no embedded platform cannot link the standalone binaries this
# suite drives. Whether that is an ERROR or a SKIP depends on what the caller
# asked for, and EMBED_PLATFORM already says: set means they wanted an embedded
# hull and did not get one (a real misbuild - ci.yml sets it for this job), unset
# means they never asked and this host simply cannot run the suite.
#
# Without the distinction it is one or the other wrongly: a hard failure makes a
# Windows probe red for an unsupported configuration, and an unconditional skip
# would let the CI job go green while testing nothing.
e2e-htmx-playwright-build: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	@if $(BUILDDIR)/hull doctor --json 2>/dev/null | grep -q '"hull_build":"ready"'; then \
	    MODE=build sh tests/e2e_htmx_playwright.sh; \
	elif [ -n "$(EMBED_PLATFORM)" ]; then \
	    echo "e2e-htmx-playwright-build: EMBED_PLATFORM is set but this hull did not embed a platform."; \
	    echo "  That is a failed build, not an unsupported host. Run: make platform && make EMBED_PLATFORM=1"; \
	    exit 1; \
	else \
	    echo "SKIP: e2e-htmx-playwright-build (this hull has no embedded platform, so it cannot link an app)"; \
	    echo "      Build one with: make platform && make EMBED_PLATFORM=1"; \
	fi

e2e-jwt-asym: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_jwt_asym.sh

e2e-oauth: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_oauth.sh

# hull/ssh through a REAL WebSocket relay (tests/fixtures/ws_tcp_shim.py).
# Two phases: the tunnel seam always runs (python3 only), and a full SSH
# handshake/exec runs where sshd is available. The unit suites drive
# ssh.connect against a FAKE relay; this is the leg with sockets in it.
e2e-ssh-tunnel: $(BUILDDIR)/hull
	sh tests/e2e_ssh_tunnel.sh

# hull/ssh in both runtimes against the same peers: denied, timeout, the
# live-stream cap, a wait refused in a transaction, a request cancelled at
# shutdown, SIGTERM with a parked stream, and (with sshd) host_changed /
# host_unknown / exec. Every scenario asserts the same code for Lua and JS.
.PHONY: e2e-ssh-parity
e2e-ssh-parity: $(BUILDDIR)/hull
	sh tests/e2e_ssh_parity.sh

# Passphrase-protected OpenSSH keys, checked against ssh-keygen as the oracle
# rather than against ourselves - a round trip would pass just as happily with
# a wrong KDF, consistently wrong.
.PHONY: e2e-ssh-key-passphrase
e2e-ssh-key-passphrase: $(BUILDDIR)/hull
	sh tests/e2e_ssh_key_passphrase.sh

e2e-totp: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_totp.sh

e2e-auth-flows: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_auth_flows.sh

e2e-auth-flows-2fa: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_auth_flows_2fa.sh

e2e-auth-flows-hardening: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_auth_flows_hardening.sh

e2e-sign-in-events: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_sign_in_events.sh

e2e-sandbox: $(BUILDDIR)/hull
	sh tests/e2e_sandbox.sh

# Q1: Hull's real Seatbelt profile, probed with sandbox_check() against a live
# server (macOS only; skips elsewhere).
e2e-seatbelt: $(BUILDDIR)/hull
	sh tests/e2e_seatbelt.sh
# M1 release gates (Linux): --require-kernel-sandbox refuses without Landlock,
# MDWE on after phase 2 and an exec gain refused (the probe needs
# `make HL_SANDBOX_TEST_HOOKS=1`; skipped without it).
e2e-sandbox-gates: $(BUILDDIR)/hull
	sh tests/e2e_sandbox_gates.sh
# A refused kl_http_request_await_body / send_response is handled
# (include/hull/keel_calls.h; needs `make HL_KEEL_REFUSE_TEST_HOOKS=1`,
# skipped without it).
.PHONY: e2e-keel-refusals
e2e-keel-refusals: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_keel_refusals.sh

e2e-examples: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_examples.sh

# CLI-mode (app.main) examples: invoke + check stdout/exit. Distinct
# from e2e-examples which is HTTP-focused.
e2e-cli: $(BUILDDIR)/hull
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_cli.sh

.PHONY: e2e-db-open-failure
e2e-db-open-failure: $(BUILDDIR)/hull
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_db_open_failure.sh

.PHONY: e2e-cli-poll
e2e-cli-poll: $(BUILDDIR)/hull
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_cli_poll.sh

# app.main observes SIGINT / SIGTERM (shared/main_signal.h, platform gap 7):
# both runtimes, on whichever runner this build has.
.PHONY: e2e-cli-interrupt
e2e-cli-interrupt: $(BUILDDIR)/hull
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_cli_interrupt.sh

# The per-user state directory and the @state/ fs root (shared/state_dir.h,
# platform gap 3): both runtimes, sandboxed.
.PHONY: e2e-state-dir
e2e-state-dir: $(BUILDDIR)/hull
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_state_dir.sh

# A declared secret leaves the environment and "$VAR" still resolves, both
# runners (H9, shared/secret_env.h).
.PHONY: e2e-secret-env
e2e-secret-env: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_secret_env.sh

# Absolute, read-only fs grants (fs_policy.h HL_FS_ROOT_ABSOLUTE) under the
# kernel sandbox, both runtimes.
.PHONY: e2e-fs-absolute
e2e-fs-absolute: $(BUILDDIR)/hull
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_fs_absolute.sh

# A rootless BUILT tool (gap 3, PR 3): everything under @state/, run from the
# home directory and from /. Needs the platform library to build it with.
.PHONY: e2e-state-dir-built
e2e-state-dir-built: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_state_dir_built.sh

# The security receipt and the `hardened` profile (shared/posture.h, M3): the
# server runner from `hull app.lua`, the app.main runner through a built CLI
# (needs the platform library to build it with).
.PHONY: e2e-security-profile
e2e-security-profile: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	HULL=$(BUILDDIR)/hull sh tests/e2e_security_profile.sh

# The process's own identity (cap/self.h): app.binary().sha256 of a built
# binary is its file's SHA-256 in both runners; app.process() and fs.stat's
# uid / gid against id(1). Needs the platform library for the built legs.
.PHONY: e2e-self-identity
e2e-self-identity: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	HULL_BIN=$(BUILDDIR)/hull sh tests/e2e_self_identity.sh

# hull build leaves tests/ and the root tooling configs out of the binary,
# lists them, and refuses an app that loads one (hsctl gap 11): a Lua and a
# TypeScript app, a signed build verified. Needs the platform library.
.PHONY: e2e-build-excludes
e2e-build-excludes: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	HULL=$(BUILDDIR)/hull sh tests/e2e_build_excludes.sh

e2e-migrate: $(BUILDDIR)/hull
	sh tests/e2e_migrate.sh

.PHONY: e2e-analyze
e2e-analyze: $(BUILDDIR)/hull
	sh tests/e2e_analyze.sh

# A build plugin as a Hull app on one channel, against a fake host
# (docs/buildcontext_design.md §9.1): Lua / JS parity, the preset, protocol
# errors. The host speaks the channel with the shared codec only.
$(BUILDDIR)/e2e_build_plugin_drive: $(TESTDIR)/e2e_build_plugin_drive.c $(CHILD_CHANNEL_OBJ) $(PLAIN_VALUE_OBJ) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $< $(CHILD_CHANNEL_OBJ) $(PLAIN_VALUE_OBJ) $(LDFLAGS)

.PHONY: e2e-build-plugin
e2e-build-plugin: $(BUILDDIR)/hull $(BUILDDIR)/e2e_build_plugin_drive
	HULL=$(BUILDDIR)/hull DRIVE=$(BUILDDIR)/e2e_build_plugin_drive sh tests/e2e_build_plugin.sh

.PHONY: e2e-generation
# A pipeline generation handed to an app run from source: the loaders'
# overlay in Lua and JavaScript, hull test, the refusals.
e2e-generation: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_generation.sh

.PHONY: e2e-typescript
# TypeScript erasure through the build pipeline: stdlib:ts-erase@1 on the
# typescript route, the result store, the refusals, the plugin's own tests.
e2e-typescript: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_typescript.sh

# hull dev's type check after each reload, with a stand-in compiler
# (tests/e2e_dev_types.sh).
.PHONY: e2e-dev-types
e2e-dev-types: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_dev_types.sh

# The TypeScript examples through hull types / test / run / manifest / deploy /
# build / inspect / verify (tests/e2e_typescript_examples.sh).
.PHONY: e2e-typescript-examples
e2e-typescript-examples: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_typescript_examples.sh

.PHONY: e2e-plugins
# `hull plugins list|run`: registration, the inventory demonstration plugin in
# Lua and JavaScript over a Lua and a JavaScript app, the build result store.
e2e-plugins: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_plugins.sh

.PHONY: e2e-project-discovery
# This E2E runs late in the CI job, after many steps that churn the shared build/ tree
# with config-sentinel flag flips (feature/flavor/cross-build tests). Those can leave
# build/hull stale/incomplete (observed: a hull missing the `inspect` subcommand), and the
# plain $(BUILDDIR)/hull prerequisite treats a stale-but-present binary as up-to-date. Force
# a clean rebuild of the binary (and cmd_agent.o, which carries the `inspect` dispatch) from
# current source, matching the "don't trust mutable build/ state" convention used elsewhere.
e2e-project-discovery:
	rm -f $(BUILDDIR)/hull $(BUILDDIR)/cmd_agent.o
	$(MAKE) $(BUILDDIR)/hull
	HULL_E2E_EXPECT_JS=1 sh tests/e2e_project_discovery.sh

.PHONY: e2e-project-discovery-lua
# The JS-less side of the SAME lifecycle, PINNED so it can never silently
# run the analyzable branch. A clean RUNTIME=lua build drops QuickJS + the JS frontend
# (HL_FRONTEND_JS unset), so the JS frontend is honestly unavailable. This recipe does its own
# clean rebuild into an isolated binary (guards the #365 stale-build failure class) and asserts
# HULL_E2E_EXPECT_JS=0 (a mismatch is a hard fail). Runs as its own CI job (it clobbers build/).
e2e-project-discovery-lua:
	$(MAKE) clean
	$(MAKE) RUNTIME=lua $(BUILDDIR)/hull
	cp $(BUILDDIR)/hull $(BUILDDIR)/hull-lua-only
	@echo "assert: the lua-only binary carries ZERO QuickJS / JS-frontend symbols"
	@if nm $(BUILDDIR)/hull-lua-only 2>/dev/null | grep -E 'hl_js_gen_|JS_NewRuntime|JS_NewContext|JS_Eval'; then \
		echo "FAIL: JS_* / hl_js_gen_ symbols present in the lua-only hull"; exit 1; \
	else echo "ok: no hl_js_gen_ / QuickJS symbols"; fi
	HULL=$(BUILDDIR)/hull-lua-only HULL_E2E_EXPECT_JS=0 sh tests/e2e_project_discovery.sh

# PostgreSQL backend end-to-end (needs Docker; builds its own POSTGRES hull).
e2e-postgres:
	sh tests/e2e_postgres.sh

# MySQL/MariaDB backend end-to-end (needs Docker; builds its own MYSQL hull).
e2e-mysql:
	sh tests/e2e_mysql.sh

# Valkey/Redis KV backend end-to-end against a real server (local redis-server
# or docker valkey/redis). e2e-valkey exercises hull.kv / hull.cache against a
# HL_ENABLE_VALKEY=1 hull; e2e-feature-valkey builds its own EMBED_PLATFORM base
# + feature archive and validates the --with=valkey compose. Both SKIP with no
# server. The compiled-in build must be HL_ENABLE_VALKEY=1: the recipe sub-makes
# it FIRST so `make e2e-valkey` works from any tree state - invoking `make
# e2e-valkey` alone would otherwise flip the build-config fingerprint (VALKEY=0)
# and the config-sentinel would clean a previously-built HL_ENABLE_VALKEY=1 hull.
.PHONY: e2e-valkey e2e-feature-valkey
e2e-valkey:
	$(MAKE) HL_ENABLE_VALKEY=1 $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_valkey.sh

e2e-feature-valkey:
	sh tests/e2e_feature_valkey.sh

e2e-templates: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_templates.sh

.PHONY: e2e-template-parity
e2e-template-parity: $(BUILDDIR)/hull
	sh tests/e2e_template_parity.sh

.PHONY: e2e-hex-parity
e2e-hex-parity: $(BUILDDIR)/hull
	sh tests/e2e_hex_parity.sh

.PHONY: e2e-email
e2e-email: $(BUILDDIR)/hull
	sh tests/e2e_email.sh

.PHONY: e2e-uuid
e2e-uuid: $(BUILDDIR)/hull
	sh tests/e2e_uuid.sh

.PHONY: e2e-cache-module
e2e-cache-module: $(BUILDDIR)/hull
	sh tests/e2e_cache_module.sh

.PHONY: e2e-kv
e2e-kv: $(BUILDDIR)/hull
	sh tests/e2e_kv.sh

.PHONY: e2e-ratelimit-parity
e2e-ratelimit-parity: $(BUILDDIR)/hull
	sh tests/e2e_ratelimit_parity.sh

.PHONY: e2e-config-parity
e2e-config-parity: $(BUILDDIR)/hull
	sh tests/e2e_config_parity.sh

.PHONY: e2e-retry
e2e-retry: $(BUILDDIR)/hull
	sh tests/e2e_retry.sh

.PHONY: e2e-logx-parity
e2e-logx-parity: $(BUILDDIR)/hull
	sh tests/e2e_logx_parity.sh

.PHONY: e2e-naming-aliases
e2e-naming-aliases: $(BUILDDIR)/hull
	sh tests/e2e_naming_aliases.sh

.PHONY: e2e-csrf-cookie-fallback
e2e-csrf-cookie-fallback: $(BUILDDIR)/hull
	sh tests/e2e_csrf_cookie_fallback.sh

.PHONY: e2e-validate-parity
e2e-validate-parity: $(BUILDDIR)/hull
	sh tests/e2e_validate_parity.sh

# Modular local-module resolution parity (0.13.1 PR#2): one resolution rule
# across dev-run + manifest-extraction/build; Lua+JS; escape fail-closed; a
# composition-controlling extraction failure is fatal. Needs an embedded hull
# (hull build), so the CI e2e job runs it after `make EMBED_PLATFORM=1`.
.PHONY: e2e-modular-resolution
e2e-modular-resolution: $(BUILDDIR)/hull
	sh tests/e2e_modular_resolution.sh

# JS manifest extraction is isolated in a child process (#427): a QuickJS
# teardown abort must not reach `hull build`. Needs an embedded hull, so CI
# runs it in the same job as e2e-modular-resolution, after EMBED_PLATFORM=1.
.PHONY: e2e-manifest-extract-isolation
e2e-manifest-extract-isolation: $(BUILDDIR)/hull
	sh tests/e2e_manifest_extract_isolation.sh

.PHONY: e2e-path-parity
e2e-path-parity: $(BUILDDIR)/hull
	sh tests/e2e_path_parity.sh

.PHONY: e2e-token-interop
e2e-token-interop: $(BUILDDIR)/hull
	sh tests/e2e_token_interop.sh

e2e-agent: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_agent.sh

e2e-context: $(BUILDDIR)/hull
	sh tests/e2e_context.sh

e2e-mcp: $(BUILDDIR)/hull
	sh tests/e2e_mcp.sh

e2e-agent-api: $(BUILDDIR)/hull
	RUNTIME=$(RUNTIME) sh tests/e2e_agent_api.sh

e2e-compute: $(BUILDDIR)/hull
	sh tests/e2e_compute.sh

# Model-2 async SMTP (Lua binding) end to end: async completion + registry-empty,
# prompt post-resolution cancellation, cap-zero immediacy, exact audit metadata,
# and a clean shutdown with an op in flight. Set HULL_DEBUG_BIN to a `make debug`
# hull to also run the shutdown leg under ASan.
.PHONY: e2e-smtp
e2e-smtp: $(BUILDDIR)/hull
	sh tests/e2e_smtp.sh

# The SMTP/HTTP-client feature composition boundary: the model-2 async SMTP objects
# follow cap/smtp.c's feature gate (all in libhull_feature-http.a, none base-resident),
# so a non-SMTP composed app links none of them (no dangling hl_smtp_audit_complete)
# and an SMTP app composes the whole set. Runs after e2e-smtp so CI covers it too.
.PHONY: e2e-smtp-link-seam
e2e-smtp-link-seam: $(BUILDDIR)/hull
	sh tests/e2e_smtp_link_seam.sh

# Windowed fs.mmap({offset,length}) binding (mapped-spans, item A).
.PHONY: e2e-spans-mmap
e2e-spans-mmap: $(BUILDDIR)/hull
	sh tests/e2e_spans_mmap.sh

# compute.call({spans=...}) parse + validation, Lua + JS (mapped-spans 3a, item C).
.PHONY: e2e-spans-bind
e2e-spans-bind: $(BUILDDIR)/hull
	sh tests/e2e_spans_bind.sh

# Async span forwarding: pooled compute.async.call with spans, Lua + JS (item D.4).
.PHONY: e2e-spans-async
e2e-spans-async: $(BUILDDIR)/hull
	sh tests/e2e_spans_async.sh

# Persistent-instance async baseline, Lua + JS (issue #316 busy-guard fix).
.PHONY: e2e-persistent-async
e2e-persistent-async: $(BUILDDIR)/hull
	sh tests/e2e_persistent_async.sh

# Lua compute.async worker-trap surfacing (issue #317): a trap must raise/500,
# not hang the request. Live-server (curl) because the bug is in the async
# resume of a suspended connection.
e2e-compute-async-trap: $(BUILDDIR)/hull
	sh tests/e2e_compute_async_trap.sh

# Compute AOT reads shared-heap bytes (spans + compute.segment) via the real
# hull build path (--enable-shared-heap). Needs an embedded hull + wamrc; skips
# cleanly otherwise (a dedicated CI job provides both, non-skippable). (#326)
# NB: this test needs an EMBEDDED hull (make EMBED_PLATFORM=1). Any bare `make`
# without EMBED_PLATFORM=1 trips the config sentinel and clobbers the embedded
# build/hull back to non-embedded -- so invoking this target as a plain
# `make e2e-compute-aot-shared-heap` would delete the very hull it needs. Run it
# as `make EMBED_PLATFORM=1 e2e-compute-aot-shared-heap`, or run the script
# directly (as CI does): `sh tests/e2e_compute_aot_shared_heap.sh`.
.PHONY: e2e-compute-aot-shared-heap
e2e-compute-aot-shared-heap:
	sh tests/e2e_compute_aot_shared_heap.sh

# Audit 31: `hull build`'s AOT bounds-checks every linear-memory access (same
# embedded-hull + wamrc preconditions as above; run the script directly in CI).
.PHONY: e2e-compute-aot-bounds
e2e-compute-aot-bounds:
	sh tests/e2e_compute_aot_bounds.sh

# #336: `hull build` of a Memory64 compute plugin (needs an embedded hull + wamrc,
# same as the shared-heap E2E above). Run directly (as CI does):
# `sh tests/e2e_compute_memory64.sh`, or `make EMBED_PLATFORM=1 e2e-compute-memory64`.
.PHONY: e2e-compute-memory64
e2e-compute-memory64:
	sh tests/e2e_compute_memory64.sh

# Synchronous compute.call / instance:call forward attached spans (#325).
.PHONY: e2e-sync-spans
e2e-sync-spans: $(BUILDDIR)/hull
	sh tests/e2e_sync_spans.sh

# hull compute new / refresh-header install+refresh both Hull-owned headers
# (hull_compute.h + hull_span.h) atomically (mapped-spans 3b slice 1).
e2e-compute-headers: $(BUILDDIR)/hull
	sh tests/e2e_compute_headers.sh

# mapped_spans reference plugin driven from Lua+JS, interp + (with wamrc) AOT,
# over a non-page-aligned window using only the public hull_span.h SDK (3b slice 2).
.PHONY: e2e-spans-example
e2e-spans-example: $(BUILDDIR)/hull
	sh tests/e2e_spans_example.sh

# Multiple named spans: declaration-order discovery + name lookup (+ unknown -1),
# Lua+JS on interpreter + (with wamrc) AOT, public hull_span.h SDK (3b final slice).
.PHONY: e2e-spans-multi
e2e-spans-multi: $(BUILDDIR)/hull
	sh tests/e2e_spans_multi.sh

# Sparse > 4 GiB window (exact 64-bit foffset) + hull_span_setup capacity + real-
# window bounded reads, Lua+JS interp + AOT, public hull_span.h SDK (3b completion).
.PHONY: e2e-spans-hugefile
e2e-spans-hugefile: $(BUILDDIR)/hull
	sh tests/e2e_spans_hugefile.sh

e2e-compute-dev: $(BUILDDIR)/hull
	sh tests/e2e_compute_dev.sh

# Stream chunk-metadata SDK helpers (hull_stream_is_first/is_last/chunk_index),
# restored to the canonical hull_compute.h; Lua+JS interp + AOT (#331).
.PHONY: e2e-stream-meta
e2e-stream-meta: $(BUILDDIR)/hull
	sh tests/e2e_stream_meta.sh

# AOT artifact cache (requires wamrc - skipped cleanly when absent).
e2e-aot-cache: $(BUILDDIR)/hull
	sh tests/e2e_aot_cache.sh

# `hull cache list|prune|clear` + HULL_CACHE_DIR isolation.
e2e-cache: $(BUILDDIR)/hull
	sh tests/e2e_cache.sh

# Concurrent-writer stress test: N hull processes hammer the same
# cache root. Slow (~30s, spawns ~16 hull instances) - kept out of
# the default `make e2e` runs; CI invokes explicitly.
e2e-cache-concurrent: $(BUILDDIR)/hull
	sh tests/e2e_cache_concurrent.sh

# Run the cache e2e suite against a cosmopolitan-built hull. Slow
# (rebuilds platform + hull with cosmocc). The wrapper script verifies
# the binary is a cosmo APE, then delegates to e2e_cache.sh with HULL
# overridden.
#
# The SKIP must end the whole recipe: as a recipe line of its own, its
# `exit 0` left only that line's shell and make ran platform-cosmo anyway
# (which rebuilds build/ under a native hull).
#
# NO `$(MAKE) clean` HERE. platform-cosmo ends by copying the two
# arch archives INTO $(BUILDDIR) (Makefile: `cp $(COSMO_STAGE)/*`),
# and clean is `rm -rf $(BUILDDIR)` - so cleaning here deleted the
# very files the next line needs, and the target died on
# No rule to make target 'build/libhull_platform.x86_64-cosmo.a'
# It was also redundant: platform-cosmo cleans internally between
# its two arch passes, so what it leaves is already a clean tree
# plus the archives.
#
# The config-sentinel still fires on the flag flip below, which is
# fine: it removes named Hull objects plus PLATFORM_LIB_PURGE, and
# that is only libhull_platform.a - the *-cosmo.a archives survive.
e2e-cache-cosmo:
	@if ! command -v cosmocc >/dev/null 2>&1; then \
		echo "SKIP: cosmocc not on PATH"; \
	else \
		$(MAKE) platform-cosmo && \
		$(MAKE) CC=cosmocc EMBED_PLATFORM=cosmo -j8 && \
		HULL=$(BUILDDIR)/hull sh tests/e2e_cache_cosmo.sh; \
	fi

e2e-compiler-free: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	sh tests/e2e_compiler_free.sh

# H5: a hull build app is PIE / full RELRO / NX stack on a cc that defaults to
# none of them (Linux; skipped elsewhere).
e2e-app-link-hardening: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	sh tests/e2e_app_link_hardening.sh

e2e-linker: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	sh tests/e2e_linker.sh

# The zig linker backend (hull build --linker=zig). Runs on Linux x86_64 only
# (a foreign-target link needs a matching platform lib); skips elsewhere.
e2e-linker-zig: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	sh tests/e2e_linker_zig.sh

e2e-cross-build:
	sh tests/e2e_cross_build.sh

# Full musl support: builds hull under musl (Alpine) and runs emit-path compute
# + HTTP apps AND a fully static Tier B (--linker=lld-static) app. Self-re-execs
# into Docker on a non-musl host. No prereqs (it does its own musl build). See
# tests/e2e_musl.sh + docs/musl_build.md. (Supersedes the old e2e_tierb_musl.sh,
# which only static-linked a toy stub, not a real Hull app.)
e2e-musl:
	sh tests/e2e_musl.sh

# The musl CROSS-build loop (audit #4c): a glibc host builds the musl archive set
# (scripts/build_musl_platform.sh, Alpine), stages it + zig, then
# `hull build --target=x86_64-linux-musl --linker=zig` a compute app and RUNS the
# static musl result in Alpine. Linux x86_64 + Docker + zig; skips elsewhere. An
# EMBED_PLATFORM hull is needed to compose, so it depends on the platform lib.
e2e-musl-cross: $(BUILDDIR)/hull $(BUILDDIR)/libhull_platform.a
	sh tests/e2e_musl_cross.sh

# Assemble a self-contained musl static-link floor (crt*.o + libc.a + libgcc.a)
# for Tier B (`hull build --linker=lld-static`) - the contents of a
# `hull tools install libc-musl-<arch>` bundle. Run on a musl host (Alpine).
# DEST overrides the destination (default ~/.hull/tools/libc-musl-<arch>).
floor-musl:
	sh scripts/build_musl_floor.sh "$(if $(DEST),$(DEST),$(HOME)/.hull/tools/libc-musl-$(shell uname -m | sed -e s/arm64/aarch64/))"

# `hull build --flavor` MVP. Builds the pure-compute platform lib itself.
e2e-build-flavor: $(BUILDDIR)/hull
	sh tests/e2e_build_flavor.sh

# Composed-feature signature e2e (issue #114). Rebuilds the platform lib + hull
# TWICE with a test key, so it is slow (~minutes) and NOT part of the default
# e2e sweep - run it explicitly. It is the only local coverage of the gethull
# platform-sig layer (dev builds otherwise use the all-zeros placeholder).
e2e-composed-sig: $(BUILDDIR)/hull
	sh tests/e2e_composed_sig.sh
.PHONY: e2e-composed-sig

e2e-install:
	sh tests/e2e_install.sh

e2e-ca-bundle: $(BUILDDIR)/hull $(BUILDDIR)/test_cacert
	sh tests/e2e_ca_bundle.sh

e2e-update: $(BUILDDIR)/hull
	sh tests/e2e_update.sh

# Tools install (hermetic: HOME redirected, no network in fast path).
e2e-tools: $(BUILDDIR)/hull
	sh tests/e2e_tools.sh

# First-run developer experience: doctor's state classification + platform-
# aware advice, CLI logging hygiene (no internal src/hull/*.c coordinates by
# default, restored under --verbose), and the POSIX half of the build-artifact
# contract (default name unchanged, one shippable binary in the app root). The
# Windows half runs on a real Windows runner in cosmocc-windows-e2e.yml.
.PHONY: e2e-onboarding
e2e-onboarding: $(BUILDDIR)/hull
	sh tests/e2e_onboarding.sh

# ── TUI e2e (smoke + interactive PTY-driven) ───────────────────────
#
# The interactive part shells out to the e2e_tui_drive helper which
# spawns the hull binary under a PTY and feeds it scripted input.
# Built whenever the hull binary carries TUI (HULL_HAS_TUI = a TUI-compiled
# base OR a TUI-free base that force-loads the feature archive for its own
# --tui commands); skipped only on a fully TUI-less build.

ifeq ($(HULL_HAS_TUI),1)
# forkpty is in libutil on Linux (libSystem on macOS / BSD; cosmo has none).
E2E_TUI_DRIVE_LIBS :=
ifeq ($(UNAME_S),Linux)
ifndef COSMO
E2E_TUI_DRIVE_LIBS := -lutil
endif
endif
$(BUILDDIR)/e2e_tui_drive: $(TESTDIR)/e2e_tui_drive.c | $(BUILDDIR)
	$(CC) -std=c11 -Wall -Wextra -O2 -o $@ $< $(E2E_TUI_DRIVE_LIBS)
E2E_TUI_DEPS := $(BUILDDIR)/hull $(BUILDDIR)/e2e_tui_drive
else
E2E_TUI_DEPS := $(BUILDDIR)/hull
endif

e2e-tui: $(E2E_TUI_DEPS)
	sh tests/e2e_tui.sh

# app.main reads a secret without echo (ctx.stdin read_secret / readSecret,
# platform gap 4): on a PTY the key is not echoed and echo comes back, Ctrl-C
# while it waits is "interrupted", a pipe gives one line with no prompt, and
# test.run_main's stdin feeds it. Both runtimes, sandboxed. The terminal cases
# skip without e2e_tui_drive.
.PHONY: e2e-read-secret
e2e-read-secret: $(E2E_TUI_DEPS)
	sh tests/e2e_read_secret.sh

hull-test-examples: $(BUILDDIR)/hull
	@for dir in examples/hello examples/rest_api examples/bench_db examples/auth \
	            examples/jwt_api examples/crud_with_auth examples/middleware examples/webhooks \
	            examples/entry examples/timers examples/cli_modular examples/tui_modular \
	            examples/rest_api_modular examples/rest_api_ts examples/cli_modular_ts; do \
		echo "=== hull test $$dir ===" && \
		output=$$($(BUILDDIR)/hull test "$$dir" 2>&1; true) && \
		echo "$$output" && \
		if echo "$$output" | grep -qE "[0-9]+ failed"; then exit 1; fi; \
	done


e2e-types: $(BUILDDIR)/hull
	sh tests/e2e_types.sh

# hull check --types (tests/e2e_check_types.sh): stand-in compilers for the
# lookup order and exit statuses, and the pinned tsc when it is installed
# (HULL_REQUIRE_TSC=1 fails instead of skipping without it; CI job `types`).
.PHONY: e2e-check-types
e2e-check-types: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_check_types.sh

# hull check and the app's signature (tests/e2e_check_signed.sh, hsctl gap 10):
# unsigned, --require-signature, signed and tampered apps in both runtimes. The
# signed cases need the platform lib + runtime archives `make e2e-build` leaves
# in build/ (HULL_REQUIRE_BUILD=1 fails instead of skipping; CI job
# build-pipeline runs the script directly after e2e-build). Run it with the
# flags build/ was made with (make EMBED_PLATFORM=1 e2e-check-signed), or a
# config change purges the platform lib first.
.PHONY: e2e-check-signed
e2e-check-signed: $(BUILDDIR)/hull
	HULL=$(BUILDDIR)/hull sh tests/e2e_check_signed.sh

# A pipeline generation handed to an app run from source (shared/
# generation.c) and the loaders' overlay it installs (vfs.c).
$(BUILDDIR)/test_generation: $(TESTDIR)/hull/test_generation.c $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -o $@ $< $(TEST_COMMON_LIBS) $(LDFLAGS)

# e2e_plugins' terminal case (plugins_audit51.generation_tty_refused) runs
# under the PTY driver where it is built; E2E_TUI_DEPS is defined above.
e2e-plugins: $(E2E_TUI_DEPS)
