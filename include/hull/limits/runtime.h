/*
 * hull/limits/runtime.h - Lua + QuickJS runtime memory / instruction limits
 *
 * Used by runtime/lua and runtime/js and by code that constructs
 * HlLuaConfig / HlJsConfig defaults (mainly main.c).
 *
 * Depends on core.h for HL_MODULE_MAX_SIZE (used in HL_SCRATCH_SIZE).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_LIMITS_RUNTIME_H
#define HL_LIMITS_RUNTIME_H

#include "hull/limits/core.h"

/* ── Runtime memory ────────────────────────────────────────────────── */

#define HL_SCRATCH_SIZE       (HL_MODULE_MAX_SIZE + 256 * 1024) /* module load + request scratch */
#define HL_LUA_DEFAULT_HEAP   (64 * 1024 * 1024) /* 64 MB */
#define HL_JS_DEFAULT_HEAP    (64 * 1024 * 1024) /* 64 MB */
#define HL_JS_DEFAULT_STACK   (1 * 1024 * 1024)  /* 1 MB */
#define HL_JS_GC_THRESHOLD    (256 * 1024)       /* 256 KB */
/* Bound watched requests before accepting an abort callback or promise.
 * Saturation never drops an already accepted observer. The smaller test
 * capacity exercises the boundary with fewer live connections. */
#ifdef HL_REQ_NOTIFY_TEST_CAP
#if HL_REQ_NOTIFY_TEST_CAP < 1 || HL_REQ_NOTIFY_TEST_CAP > 1024
#error "HL_REQ_NOTIFY_TEST_CAP must be in [1, 1024]"
#endif
#define HL_REQ_NOTIFY_MAX_WATCHED HL_REQ_NOTIFY_TEST_CAP
#else
#define HL_REQ_NOTIFY_MAX_WATCHED 1024u
#endif

/* Separately bounded Web task and AbortSignal.timeout pools. Both are
 * charged to the runtime heap, independent of request notifications. */
#define HL_WEB_TIMER_MAX_PENDING 1024u
#define HL_ABORT_TIMEOUT_MAX_PENDING 1024u

/* ── Instruction limits ────────────────────────────────────────────── */

#define HL_DEFAULT_INSTRUCTIONS (100 * 1000 * 1000) /* 100M per handler */

/* ── Response headers ──────────────────────────────────────────────── */

/* Total bytes of headers app code may add to one response (res:header /
 * res.header). They are appended to Keel's header buffer, which lives
 * outside the script heap, so the heap limit did not bound it: a loop of
 * res:header calls grew it to all of memory (audit 9 M1). */
#define HL_RES_HEADER_BYTES_MAX (64 * 1024)

/* ── Blob reader ───────────────────────────────────────────────────── */

/* Most bytes one blob reader read(n) returns: n is the app's, and the buffer
 * was allocated at n whatever the blob held (audit 15). A reader returns up
 * to n bytes per call, so a larger n only means more calls. */
#define HL_BLOB_READ_CHUNK_MAX (16 * 1024 * 1024)

/* Instruction-budget units charged for opening a blob writer / reader: the
 * open is a handful of syscalls and descriptors no interpreter step sees
 * (audit 34). The live handles are also capped (HL_BLOB_MAX_LIVE_HANDLES). */
#define HL_BLOB_OPEN_UNITS 1024

#endif /* HL_LIMITS_RUNTIME_H */
