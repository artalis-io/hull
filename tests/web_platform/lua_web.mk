# Append after Makefile. Works with RUNTIME=lua or the combined runtime.
lua_web_objs := $(filter-out $(BUILDDIR)/entry.o,$(HULL_LINK_OBJS))
.PHONY: test-lua-web
test-lua-web: $(lua_web_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_ARCHIVE) | $(RUNTIME_FEATURE_LIBS)
	$(CC) $(CFLAGS) $(INCLUDES) -c -o $(BUILDDIR)/lua_web.o tests/web_platform/lua_web.c
	$(CC) $(LDFLAGS) -o $(BUILDDIR)/lua_web $(BUILDDIR)/lua_web.o $(lua_web_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_LDFLAGS) $(WGPU_LIB) $(WGPU_FRAMEWORKS) $(DUCKDB_LIBS) -lm -lpthread
	$(BUILDDIR)/lua_web $(HL_ENABLE_TEXT_DECODER) $(HL_ENABLE_HEADERS) $(HL_ENABLE_URL_SEARCH_PARAMS) $(HL_ENABLE_BLOB) $(HL_ENABLE_FILE) $(HL_ENABLE_FORM_DATA)
