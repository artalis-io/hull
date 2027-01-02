subtle_crypto_lifetime_objs := $(filter-out $(BUILDDIR)/entry.o,$(HULL_LINK_OBJS))
.PHONY: test-web-subtle-crypto-lifetime
test-web-subtle-crypto-lifetime: $(subtle_crypto_lifetime_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_ARCHIVE) | $(RUNTIME_FEATURE_LIBS)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(SRCDIR)/hull/runtime/js -c -o $(BUILDDIR)/subtle_crypto_lifetime.o tests/web_platform/subtle_crypto_lifetime.c
	$(CC) $(LDFLAGS) -o $(BUILDDIR)/subtle_crypto_lifetime $(BUILDDIR)/subtle_crypto_lifetime.o $(subtle_crypto_lifetime_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_LDFLAGS) $(WGPU_LIB) $(WGPU_FRAMEWORKS) $(DUCKDB_LIBS) -lm -lpthread
	$(BUILDDIR)/subtle_crypto_lifetime
