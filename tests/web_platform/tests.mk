# Additional test targets only. Invoke with make -f Makefile -f tests/web_platform/tests.mk.
# SPDX-License-Identifier: AGPL-3.0-or-later
WEB_TESTS := tests/web_platform
WEB_HOST_OBJS := $(MANIFEST_JS_OBJ) $(MODULE_OBJ) $(CAP_TEST_JS_OBJ) $(STDLIB_FEATURE_OBJ) \
    $(APP_ENTRIES_DEFAULT_OBJ) $(STDLIB_REGISTRY_O) $(STDLIB_RT_REGISTRY_OBJS) \
    $(STDLIB_TOOLCHAIN_REGISTRY_O) $(VFS_OBJ) $(PATH_NORM_OBJ) $(THREAD_AFFINITY_OBJ) \
    $(CACHE_DIR_OBJ) $(FS_UTIL_OBJ) $(BLOB_STORE_OBJ) $(CACHE_REGISTRY_OBJ) \
    $(RUNTIME_CACHE_COMMON_OBJ) $(JS_RT_OBJS) $(QJS_OBJS)

$(BUILDDIR)/web_host: $(WEB_TESTS)/host.c $(WEB_HOST_OBJS) $(TEST_COMMON_DEPS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -Isrc/hull/runtime/js -I$(VENDDIR) -o $@ $< \
	    $(filter-out $(TEST_COMMON_LIBS),$(WEB_HOST_OBJS)) $(TEST_COMMON_LIBS) $(LDFLAGS)

$(BUILDDIR)/web_scope: $(WEB_TESTS)/scope.c $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(INCLUDES) -I$(VENDDIR) -Ivendor/quickjs -o $@ $< \
	    $(FRONTEND_JS_SESSION_OBJ) $(STDLIB_JS_CLI_REGISTRY_O) $(QJS_OBJS) -lm -lpthread $(LDFLAGS)

.PHONY: web-qualification
web-qualification: $(BUILDDIR)/web_host $(BUILDDIR)/web_scope
	@test -n "$(WPT_ROOT)" || { echo "Set WPT_ROOT to the pinned WPT checkout or cache"; exit 2; }
	python3 $(WEB_TESTS)/run.py $(if $(filter 1,$(TEXT_ENCODER_ENABLED)),--text-encoder) $(if $(filter 1,$(TEXT_DECODER_ENABLED)),--text-decoder) $(if $(filter 1,$(WPT_FETCH)),--fetch) --build $(BUILDDIR) --root "$(WPT_ROOT)" --output $(BUILDDIR)/web-results.json
