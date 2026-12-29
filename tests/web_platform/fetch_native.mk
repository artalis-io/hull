# Append with -f after Makefile using the composed Fetch feature flags.
fetch_test_names := start_s cancel free resume error response last_error
fetch_test_defs := $(foreach n,$(fetch_test_names),-Dkl_http_client_$(n)=fixture_$(n))
fetch_test_objs := $(filter-out $(BUILDDIR)/entry.o $(BUILDDIR)/cap_http_stream.o,$(HULL_LINK_OBJS))

.PHONY: test-fetch-native
test-fetch-native: $(fetch_test_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_ARCHIVE) | $(RUNTIME_FEATURE_LIBS)
	$(CC) $(CFLAGS) $(INCLUDES) $(fetch_test_defs) -c -o $(BUILDDIR)/fixture_stream.o $(SRCDIR)/hull/cap/http_stream.c
	$(CC) $(CFLAGS) $(INCLUDES) $(fetch_test_defs) -I$(SRCDIR)/hull/runtime/js -c -o $(BUILDDIR)/fixture_main.o tests/web_platform/fetch_native.c
	$(CC) $(LDFLAGS) -o $(BUILDDIR)/fetch_native $(BUILDDIR)/fixture_main.o $(BUILDDIR)/fixture_stream.o $(fetch_test_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_LDFLAGS) $(WGPU_LIB) $(WGPU_FRAMEWORKS) $(DUCKDB_LIBS) -lm -lpthread
	$(BUILDDIR)/fetch_native
	$(BUILDDIR)/fetch_native heap
	$(BUILDDIR)/fetch_native slots
