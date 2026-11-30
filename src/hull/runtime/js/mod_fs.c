/*
 * mod_fs.c - hull:fs module (filesystem capabilities, mmap)
 *
 * Note: In the original monolithic modules.c, fs was inside #ifdef HL_ENABLE_WASM
 * because it shared js_mmap_class_id with compute. Now the class ID is in
 * mod_buffer.c and available unconditionally.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "mod_buffer.h"
#include "hull/cap/fs.h"
#include "hull/utils/alloc.h"
#include "internal.h"   /* hl_js_budget_charge */
#include "hull/shared/work_charge.h"   /* hl_work_bytes_units */

#include <string.h>   /* strcmp: the mmap retry */

static void js_mmap_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    HlMappedBuffer *buf = JS_GetOpaque(val, js_mmap_class_id);
    if (buf) hl_cap_fs_munmap(buf);
}

static const JSClassDef js_mmap_class = {
    "MappedBuffer",
    .finalizer = js_mmap_finalizer,
};

/* A MappedBuffer `this`: a closed one has a NULL opaque, a normal state, so
 * it is read with JS_GetOpaque (JS_GetOpaque2 throws on NULL, and close() /
 * length then returned normally with that TypeError left pending - the next
 * call that checked for an exception reported it; audit 50). Only a `this`
 * of another class throws, and the caller returns JS_EXCEPTION. Returns 0
 * with *out set (NULL when closed), or -1 with a TypeError pending. */
static int js_mmap_this(JSContext *ctx, JSValueConst this_val,
                        HlMappedBuffer **out)
{
    if (JS_GetClassID(this_val) != js_mmap_class_id) {
        JS_ThrowTypeError(ctx, "not a MappedBuffer");
        return -1;
    }
    *out = JS_GetOpaque(this_val, js_mmap_class_id);
    return 0;
}

static JSValue js_mmap_close(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlMappedBuffer *buf;
    if (js_mmap_this(ctx, this_val, &buf) < 0) return JS_EXCEPTION;
    if (buf) {
        hl_cap_fs_munmap(buf);
        JS_SetOpaque(this_val, NULL);
    }
    return JS_UNDEFINED;
}

static JSValue js_mmap_get_length(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HlMappedBuffer *buf;
    if (js_mmap_this(ctx, this_val, &buf) < 0) return JS_EXCEPTION;
    if (!buf || buf->closed) return JS_NewInt32(ctx, 0);
    return JS_NewInt64(ctx, (int64_t)buf->len);
}

/* Give the pending exception (an Error object) an own `code` of @p code and
 * re-throw it. On a failure to make the property, the new exception (out of
 * memory) is left pending instead. Always returns JS_EXCEPTION. */
static JSValue js_fs_tag_code(JSContext *ctx, const char *code)
{
    JSValue e = JS_GetException(ctx);
    if (JS_IsObject(e)) {
        JSValue c = JS_NewString(ctx, code);
        if (JS_IsException(c) ||
            JS_DefinePropertyValueStr(ctx, e, "code", c,
                                      JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE) < 0) {
            JS_FreeValue(ctx, e);
            return JS_EXCEPTION;
        }
    }
    return JS_Throw(ctx, e);
}
/* Throw an InternalError "fs.<op>: <code>" carrying an own `code` property:
 * the capability's error code (not_found, invalid_path, ...). The stdlib tells
 * one failure from another by the code, never by matching the message text
 * (audit 44: ssh's fileStore recognised a missing file by a regex on it).
 * The Lua binding returns the same code as its second result. */
static JSValue js_fs_throw(JSContext *ctx, const char *op, const char *code)
{
    JS_ThrowInternalError(ctx, "fs.%s: %s", op, code);
    return js_fs_tag_code(ctx, code);
}

/* The run's budget as the fs capability's charge function (@p ud is the
 * JSContext): every step a path resolution takes, charged as the resolver
 * does it (audit 38). Over the budget the uncatchable interrupt is left
 * pending and the walk stops; the binding returns JS_EXCEPTION after. */
int hl_js_fs_charge(void *ud, uint64_t units)
{
    return hl_js_budget_charge((JSContext *)ud, units) != 0;
}

/* One capability call under the run's charge scope. */
#define JS_FS_CHARGED(ctx, tripped, call) do {                             \
        HlFsChargeScope cs_ = hl_fs_charge_begin(hl_js_fs_charge, (ctx));   \
        call;                                                               \
        (tripped) = hl_fs_charge_end(cs_);                                  \
    } while (0)

/* Read @p size bytes of @p path into a new ArrayBuffer and return it (a
 * shorter one when the file shrank since it was sized), or throw. */
static JSValue js_fs_read_into_new_ab(JSContext *ctx, const HlFsConfig *fs,
                                      const char *path, size_t size,
                                      const char **err_msg)
{
    JSValue ab = JS_NewArrayBufferCopy(ctx, NULL, size);   /* zeroed store */
    if (JS_IsException(ab)) return ab;
    size_t ab_len = 0;
    uint8_t *store = JS_GetArrayBuffer(ctx, &ab_len, ab);
    if (!store || ab_len != size) {
        JS_FreeValue(ctx, ab);
        return js_fs_throw(ctx, "read", "read_failed");
    }
    int64_t got;
    int tripped;
    JS_FS_CHARGED(ctx, tripped,
        got = hl_cap_fs_read(fs, path, (char *)store, size, err_msg));
    if (tripped) {
        JS_FreeValue(ctx, ab);
        return JS_EXCEPTION;   /* the uncatchable interrupt, pending */
    }
    if (got < 0) {
        JS_FreeValue(ctx, ab);
        return js_fs_throw(ctx, "read", *err_msg ? *err_msg : "read_failed");
    }
    if ((size_t)got == size) return ab;
    /* What was read, not the size probed before it. */
    JSValue part = JS_NewArrayBufferCopy(ctx, store, (size_t)got);
    JS_FreeValue(ctx, ab);
    return part;
}

/* fs.read(path) - returns an ArrayBuffer with the whole file contents.
 * Two-pass: first call hl_cap_fs_read with buf=NULL to learn the size,
 * then allocate + read. Throws on error to match Hull JS conventions
 * (callers can try/catch). */
static JSValue js_fs_read(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.fs_cfg)
        return JS_ThrowInternalError(ctx,
            "fs.read: not available (declare fs.read in manifest)");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "fs.read requires (path)");

    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;

    /* Both reads resolve the path (policy select, the walk, the open) and
     * are charged for it as they go (audit 38): an empty or missing file
     * cost nothing, a deep one 26 directory opens a call, for 0 units. */
    const char *err_msg = NULL;
    int64_t size;
    int tripped;
    JS_FS_CHARGED(ctx, tripped,
        size = hl_cap_fs_read(js->base.fs_cfg, path, NULL, 0, &err_msg));
    if (tripped) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }
    if (size < 0) {
        JSValue exc = js_fs_throw(ctx, "read", err_msg ? err_msg : "read_failed");
        JS_FreeCString(ctx, path);
        return exc;
    }
    if (size == 0) {
        JS_FreeCString(ctx, path);
        return JS_NewArrayBufferCopy(ctx, (const uint8_t *)"", 0);
    }

    /* A file the heap could never hold is refused before anything is
     * allocated, and the read is charged before it runs (audit 15): the
     * buffer came from js->base.alloc - the server's allocator, outside
     * JS_SetMemoryLimit - and a whole-file read counted as one step. */
    if (js->max_heap_bytes && (uint64_t)size > (uint64_t)js->max_heap_bytes) {
        JS_FreeCString(ctx, path);
        JS_ThrowRangeError(ctx, "fs.read: file_too_large");
        return js_fs_tag_code(ctx, "file_too_large");
    }
    if (hl_js_budget_charge(ctx, hl_work_bytes_units((uint64_t)size))) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }

    /* Read straight into the ArrayBuffer's own store, which the heap limit
     * covers. No app code runs between taking its pointer and the read. */
    JSValue ab = js_fs_read_into_new_ab(ctx, js->base.fs_cfg, path, (size_t)size,
                                        &err_msg);
    JS_FreeCString(ctx, path);
    return ab;
}

/* The optional opts of fs.write: { mode: "600" } and / or { private: true }
 * (= "600"). Writes the mode (0 for none) to *out and returns 0, or throws
 * and returns -1. Same names and rules as the Lua binding
 * (hl_fs_parse_mode_string). */
static int js_fs_write_opts(JSContext *ctx, JSValueConst opts, mode_t *out)
{
    *out = 0;
    if (JS_IsUndefined(opts) || JS_IsNull(opts))
        return 0;
    if (!JS_IsObject(opts)) {
        JS_ThrowTypeError(ctx, "fs.write: opts must be an object");
        return -1;
    }
    mode_t mode = 0, priv = 0;
    JSValue vm = JS_GetPropertyStr(ctx, opts, "mode");
    if (JS_IsException(vm)) return -1;
    if (JS_IsNumber(vm)) {
        JS_FreeValue(ctx, vm);
        JS_ThrowTypeError(ctx, "fs.write: mode must be an octal string such "
                          "as \"600\", not a number (600 would be decimal)");
        return -1;
    }
    if (!JS_IsUndefined(vm)) {
        if (!JS_IsString(vm)) {
            JS_FreeValue(ctx, vm);
            JS_ThrowTypeError(ctx, "fs.write: mode must be an octal string "
                              "such as \"600\"");
            return -1;
        }
        size_t n = 0;
        const char *s = JS_ToCStringLen(ctx, &n, vm);
        JS_FreeValue(ctx, vm);
        if (!s) return -1;
        const char *err = NULL;
        int ok = hl_fs_parse_mode_string(s, n, &mode, &err);
        JS_FreeCString(ctx, s);
        if (!ok) {
            JS_ThrowTypeError(ctx, "fs.write: %s", err);
            return -1;
        }
    } else {
        JS_FreeValue(ctx, vm);
    }
    JSValue vp = JS_GetPropertyStr(ctx, opts, "private");
    if (JS_IsException(vp)) return -1;
    if (JS_IsBool(vp)) {
        if (JS_ToBool(ctx, vp)) priv = 0600;
    } else if (!JS_IsUndefined(vp)) {
        JS_FreeValue(ctx, vp);
        JS_ThrowTypeError(ctx, "fs.write: private must be a boolean");
        return -1;
    }
    JS_FreeValue(ctx, vp);
    if (priv && mode && mode != priv) {
        JS_ThrowTypeError(ctx, "fs.write: private: true and mode: \"%03o\" "
                          "disagree (private means \"600\")", (unsigned)mode);
        return -1;
    }
    *out = mode ? mode : priv;
    return 0;
}

/* fs.write(path, bytes [, opts]) - accepts ArrayBuffer / TypedArray /
 * string. opts.mode (an octal string within 0666) / opts.private (= "600")
 * set the file's permission bits; without them a new file is 0644 under the
 * umask and a replaced file keeps its bits. Throws on error; returns true on
 * success. */
static JSValue js_fs_write(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.fs_cfg)
        return JS_ThrowInternalError(ctx,
            "fs.write: not available (declare fs.write in manifest)");
    if (argc < 2)
        return JS_ThrowTypeError(ctx, "fs.write requires (path, bytes)");

    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;

    /* The options first: their getters are app code, and the buffer view
     * below is taken after the last of it. */
    mode_t mode = 0;
    if (argc >= 3 && js_fs_write_opts(ctx, argv[2], &mode) != 0) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }

    HlBufferView view = {0};
    const char *str = NULL;
    int needs_free = 0;
    if (!js_get_buffer(ctx, argv[1], &view, &str, &needs_free)) {
        JS_FreeCString(ctx, path);
        return JS_ThrowTypeError(ctx,
            "fs.write: bytes must be an ArrayBuffer, TypedArray, or string");
    }
    /* Charged BEFORE the write (audit 10, parity with Lua): one call writes
     * up to the whole heap and counted as one step. One unit per 8 bytes,
     * plus a floor for the fsyncs and rename every write does whatever its
     * size (audit 37: an empty write was free); the resolutions - the temp
     * file's create, every directory walked or made - are charged by the
     * resolver as it goes (audit 38). */
    if (hl_js_budget_charge(ctx, HL_WORK_FS_WRITE_UNITS +
                                 hl_work_bytes_units((uint64_t)view.len))) {
        if (needs_free && str) JS_FreeCString(ctx, str);
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }

    const char *err_msg = NULL;
    int rc, tripped;
    JS_FS_CHARGED(ctx, tripped,
        rc = hl_cap_fs_write_mode(js->base.fs_cfg, path,
                                  (const char *)view.data, view.len, 0, mode,
                                  &err_msg));
    if (needs_free && str) JS_FreeCString(ctx, str);
    JS_FreeCString(ctx, path);
    if (tripped) return JS_EXCEPTION;
    if (rc != 0)
        return js_fs_throw(ctx, "write", err_msg ? err_msg : "write_failed");
    return JS_TRUE;
}

/* Map the node-type enum to its stable string label (Lua/JS parity). */
static const char *js_fs_node_type_name(HlFsNodeType t)
{
    switch (t) {
    case HL_FS_NODE_FILE:    return "file";
    case HL_FS_NODE_DIR:     return "dir";
    case HL_FS_NODE_SYMLINK: return "symlink";
    default:                 return "other";
    }
}

/* fs.stat(path) -> { type, size, mode, mtime, uid, gid } | null.
 * Present -> an object; absent -> null (subsumes `exists`); error -> throw.
 * lstat semantics: a terminal symlink is type "symlink", never followed. */
static JSValue js_fs_stat(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.fs_cfg)
        return JS_ThrowInternalError(ctx,
            "fs.stat: not available (declare fs.read in manifest)");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "fs.stat requires (path)");

    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;

    /* The policy select and the fstatat (audit 37); the walk to the parent
     * directory is charged by the resolver, step by step (audit 38). */
    if (hl_js_budget_charge(ctx, HL_WORK_FS_STAT_UNITS)) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }

    const char *err = NULL;
    HlFsStatInfo info;
    int rc, tripped;
    JS_FS_CHARGED(ctx, tripped,
        rc = hl_cap_fs_stat(js->base.fs_cfg, path, &info, &err));
    JS_FreeCString(ctx, path);
    if (tripped) return JS_EXCEPTION;
    if (rc == 1) return JS_NULL;                          /* absent */
    if (rc != 0)
        return js_fs_throw(ctx, "stat", err ? err : "stat_failed");

    JSValue o = JS_NewObject(ctx);
    if (JS_IsException(o)) return o;
    /* Checked: a type string that could not be made was stored as
     * JS_EXCEPTION (audit 27). */
    JSValue tv = JS_NewString(ctx, js_fs_node_type_name(info.type));
    if (JS_IsException(tv) ||
        JS_DefinePropertyValueStr(ctx, o, "type", tv, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueStr(ctx, o, "size",
            JS_NewInt64(ctx, (int64_t)info.size), JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueStr(ctx, o, "mode",
            JS_NewInt32(ctx, (int32_t)info.mode), JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueStr(ctx, o, "mtime",
            JS_NewInt64(ctx, (int64_t)info.mtime), JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueStr(ctx, o, "uid",
            JS_NewInt64(ctx, (int64_t)info.uid), JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueStr(ctx, o, "gid",
            JS_NewInt64(ctx, (int64_t)info.gid), JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, o);
        return JS_EXCEPTION;
    }
    return o;
}

/* fs.list(dir) -> Array<{ name, type, size }>. Deterministic byte-order
 * (unsigned-byte lexicographic, shorter first). Empty dir -> []; missing or
 * denied dir -> throw. */
/* Each directory entry fs.list reads, charged as it is read (audit 37): a
 * pattern that matches nothing still reads the whole directory, inside one
 * call no interrupt poll sees. Over the budget the uncatchable trip is left
 * pending and the listing stops. */
typedef struct {
    JSContext *ctx;
    int        tripped;
} JsFsListCharge;

static int js_fs_list_charge(void *ud, uint64_t units)
{
    JsFsListCharge *c = (JsFsListCharge *)ud;
    if (c->tripped) return 1;
    if (hl_js_budget_charge(c->ctx, units)) c->tripped = 1;
    return c->tripped;
}

static JSValue js_fs_list(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.fs_cfg)
        return JS_ThrowInternalError(ctx,
            "fs.list: not available (declare fs.read in manifest)");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "fs.list requires (path)");

    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;

    /* The policy select and fdopendir; the directory's resolution is
     * charged by the resolver (audit 38). */
    if (hl_js_budget_charge(ctx, HL_WORK_FS_LIST_UNITS)) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }

    const char *err = NULL;
    HlFsDirEntry *entries = NULL;
    size_t count = 0;
    JsFsListCharge lc = { ctx, 0 };
    int rc = hl_cap_fs_list_ex(js->base.fs_cfg, path, &entries, &count,
                               js->base.alloc, js_fs_list_charge, &lc, &err);
    JS_FreeCString(ctx, path);
    if (lc.tripped)
        return JS_EXCEPTION;   /* the uncatchable trip, left pending */
    if (rc != 0)
        return js_fs_throw(ctx, "list", err ? err : "list_failed");

    JSValue arr = JS_NewArray(ctx);
    if (JS_IsException(arr)) {
        hl_cap_fs_list_free(entries, count, js->base.alloc);
        return arr;
    }
    for (size_t i = 0; i < count; i++) {
        JSValue o = JS_NewObject(ctx);
        if (JS_IsException(o)) {
            JS_FreeValue(ctx, arr);
            hl_cap_fs_list_free(entries, count, js->base.alloc);
            return JS_EXCEPTION;
        }
        /* The name comes from C-owned bytes; check its creation explicitly so an
         * allocation failure fails closed instead of setting a bogus property. */
        JSValue nm = JS_NewString(ctx, entries[i].name);
        if (JS_IsException(nm)) {
            JS_FreeValue(ctx, o);
            JS_FreeValue(ctx, arr);
            hl_cap_fs_list_free(entries, count, js->base.alloc);
            return JS_EXCEPTION;
        }
        /* The type string and every define too (audit 27). */
        JSValue tv;
        if (JS_DefinePropertyValueStr(ctx, o, "name", nm, JS_PROP_C_W_E) < 0 ||
            JS_IsException(tv = JS_NewString(ctx,
                               js_fs_node_type_name(entries[i].type))) ||
            JS_DefinePropertyValueStr(ctx, o, "type", tv, JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValueStr(ctx, o, "size",
                JS_NewInt64(ctx, (int64_t)entries[i].size), JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, o);
            JS_FreeValue(ctx, arr);
            hl_cap_fs_list_free(entries, count, js->base.alloc);
            return JS_EXCEPTION;
        }
        if (JS_DefinePropertyValueUint32(ctx, arr, (uint32_t)i, o,
                                         JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, arr);
            hl_cap_fs_list_free(entries, count, js->base.alloc);
            return JS_EXCEPTION;
        }
    }
    hl_cap_fs_list_free(entries, count, js->base.alloc);
    return arr;
}

static JSValue js_fs_mmap(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    (void)this_val;
    HlJS *js = (HlJS *)JS_GetContextOpaque(ctx);
    if (!js || !js->base.fs_cfg)
        return JS_ThrowInternalError(ctx, "fs.mmap: not available (declare fs_read in manifest)");

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "fs.mmap requires (path)");

    const char *path = JS_ToCString(ctx, argv[0]);
    if (!path) return JS_EXCEPTION;

    /* Optional second arg { offset, length } selects a windowed, page-aligned
     * mapping (mapped-spans). A bare path stays whole-file. */
    /* The map and guard registration, whatever the size (audit 37); the
     * open's resolution is charged by the resolver (audit 38). */
    if (hl_js_budget_charge(ctx, HL_WORK_FS_MMAP_UNITS)) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }

    const char *err_msg = NULL;
    HlMappedBuffer *buf;
    int64_t off = 0, length = 0;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue vo = JS_GetPropertyStr(ctx, argv[1], "offset");
        if (!JS_IsUndefined(vo) && JS_ToInt64(ctx, &off, vo) < 0) {
            JS_FreeValue(ctx, vo); JS_FreeCString(ctx, path);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, vo);
        JSValue vl = JS_GetPropertyStr(ctx, argv[1], "length");
        if (JS_IsUndefined(vl)) {
            JS_FreeCString(ctx, path);
            return JS_ThrowTypeError(ctx, "fs.mmap: window requires a length");
        }
        if (JS_ToInt64(ctx, &length, vl) < 0) {
            JS_FreeValue(ctx, vl); JS_FreeCString(ctx, path);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, vl);
        if (off < 0 || length <= 0) {
            JS_FreeCString(ctx, path);
            return JS_ThrowRangeError(ctx,
                "fs.mmap: offset must be >= 0 and length > 0");
        }
    }
    int windowed = argc >= 2 && JS_IsObject(argv[1]);
    int tripped;
    JS_FS_CHARGED(ctx, tripped,
        buf = windowed
            ? hl_cap_fs_mmap_window(js->base.fs_cfg, path,
                                    (uint64_t)off, (uint64_t)length,
                                    js->base.alloc, &err_msg)
            : hl_cap_fs_mmap(js->base.fs_cfg, path, js->base.alloc, &err_msg));
    /* Every mapping takes one of the SIGBUS guard's slots until its buffer is
     * freed, and a full table refuses the mapping (audit 20). Buffers held
     * only by a dropped cycle wait for the collector: collect once and retry
     * (audit 21). The collection is charged first (audit 39). */
    if (!tripped && !buf && err_msg &&
        strcmp(err_msg, "too_many_mappings") == 0) {
        if (hl_js_gc_for_retry(ctx)) {
            JS_FreeCString(ctx, path);
            return JS_EXCEPTION;
        }
        err_msg = NULL;
        JS_FS_CHARGED(ctx, tripped,
            buf = windowed
                ? hl_cap_fs_mmap_window(js->base.fs_cfg, path,
                                        (uint64_t)off, (uint64_t)length,
                                        js->base.alloc, &err_msg)
                : hl_cap_fs_mmap(js->base.fs_cfg, path, js->base.alloc, &err_msg));
    }
    JS_FreeCString(ctx, path);
    if (tripped) {
        if (buf) hl_cap_fs_munmap(buf);
        return JS_EXCEPTION;
    }

    if (!buf)
        return js_fs_throw(ctx, "mmap", err_msg ? err_msg : "mmap_failed");

    JSValue obj = JS_NewObjectClass(ctx, (int)js_mmap_class_id);
    if (JS_IsException(obj)) {
        hl_cap_fs_munmap(buf);
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, buf);
    return obj;
}

static int js_fs_module_init(JSContext *ctx, JSModuleDef *m)
{
    if (hl_js_check_module_declared(ctx, "hull/fs", "hull:fs") != 0) return -1;

    JSValue fs = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, fs, "read",
                      JS_NewCFunction(ctx, js_fs_read, "read", 1));
    JS_SetPropertyStr(ctx, fs, "write",
                      JS_NewCFunction(ctx, js_fs_write, "write", 2));
    JS_SetPropertyStr(ctx, fs, "stat",
                      JS_NewCFunction(ctx, js_fs_stat, "stat", 1));
    JS_SetPropertyStr(ctx, fs, "list",
                      JS_NewCFunction(ctx, js_fs_list, "list", 1));
    JS_SetPropertyStr(ctx, fs, "mmap",
                      JS_NewCFunction(ctx, js_fs_mmap, "mmap", 2));
    hl_js_export_frozen(ctx, m, "fs", fs);
    return 0;
}

int hl_js_init_fs_module(JSContext *ctx, HlJS *js)
{
    /* Register MappedBuffer class */
    JS_NewClassID(&js_mmap_class_id);
    JS_NewClass(JS_GetRuntime(ctx), js_mmap_class_id, &js_mmap_class);

    /* Set prototype with close() method and length getter */
    JSValue proto = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, proto, "close",
                      JS_NewCFunction(ctx, js_mmap_close, "close", 0));

    JSAtom length_atom = JS_NewAtom(ctx, "length");
    JS_DefinePropertyGetSet(ctx, proto, length_atom,
                            JS_NewCFunction(ctx, js_mmap_get_length, "length", 0),
                            JS_UNDEFINED, 0);
    JS_FreeAtom(ctx, length_atom);

    hl_js_set_class_proto_frozen(ctx, js_mmap_class_id, proto);

    (void)js;
    JSModuleDef *m = JS_NewCModule(ctx, "hull:fs", js_fs_module_init);
    if (!m) return -1;
    JS_AddModuleExport(ctx, m, "fs");
    return 0;
}
