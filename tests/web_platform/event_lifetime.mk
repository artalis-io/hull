# Append after Makefile with HL_ENABLE_EVENT_TARGET=1.
event_test_objs := $(filter-out $(BUILDDIR)/entry.o,$(HULL_LINK_OBJS))
.PHONY: test-event-lifetime
test-event-lifetime: $(event_test_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_ARCHIVE) | $(RUNTIME_FEATURE_LIBS)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(SRCDIR)/hull/runtime/js -c -o $(BUILDDIR)/event_lifetime.o tests/web_platform/event_lifetime.c
	$(CC) $(LDFLAGS) -o $(BUILDDIR)/event_lifetime $(BUILDDIR)/event_lifetime.o $(event_test_objs) $(KEEL_LIB) $(TUI_TOOLCHAIN_LDFLAGS) $(WGPU_LIB) $(WGPU_FRAMEWORKS) $(DUCKDB_LIBS) -lm -lpthread
	$(BUILDDIR)/event_lifetime
