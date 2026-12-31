# Append after Makefile with HL_ENABLE_EVENT_TARGET=1 HL_ENABLE_DOM_EXCEPTION=1
# HL_ENABLE_ABORT_SIGNAL=1.
abort_ownership_objs := $(filter-out $(BUILDDIR)/entry.o,$(HULL_LINK_OBJS))
.PHONY: test-abort-ownership
test-abort-ownership: $(abort_ownership_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_ARCHIVE) | $(RUNTIME_FEATURE_LIBS)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(SRCDIR)/hull/runtime/js -c -o $(BUILDDIR)/abort_ownership.o tests/web_platform/abort_ownership.c
	$(CC) $(LDFLAGS) -o $(BUILDDIR)/abort_ownership $(BUILDDIR)/abort_ownership.o $(abort_ownership_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_LDFLAGS) $(WGPU_LIB) $(WGPU_FRAMEWORKS) $(DUCKDB_LIBS) -lm -lpthread
	$(BUILDDIR)/abort_ownership
