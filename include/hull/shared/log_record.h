/*
 * log_record.h - `log.record(obj)`: one structured record, written as ONE
 * bare JSON object per line on stderr, with no time, level or tag prefix.
 *
 * A gateway that writes one JSON object per request to stderr lets journald
 * store it and operators parse it (`journalctl -u x -o cat | jq`). The other
 * log.* calls cannot do that: the log callbacks put a time, a level and
 * `[app]` in front of every record and escape its control bytes.
 *
 * The JSON is encoded in C from the app's value, never by app-replaceable
 * code: each runtime walks the value without running app code (Lua: raw
 * accessors, no metamethod; JS: own data properties of plain objects and
 * arrays, never a getter, toJSON or Proxy trap) and drives the writer below.
 * The writer escapes every C0 control, DEL and the C1 controls
 * (U+0080-U+009F) in a string as \u00NN, and writes each byte that is not
 * part of a well-formed UTF-8 sequence as �, so the line is valid JSON
 * whatever the bytes and holds no byte a terminal acts on. The line is then
 * passed through hl_json_write_terminal_safe (json_term_safe.h) as well.
 *
 * Bounds: the JSON text at most HL_LOG_RECORD_MAX_BYTES, nesting at most
 * HL_LOG_RECORD_MAX_DEPTH containers, at most HL_LOG_RECORD_MAX_ITEMS values
 * and keys visited (a JS `undefined` property writes nothing, so the output
 * size alone does not bound the walk). A cycle on the current path is
 * refused. Past any bound the call raises; nothing is written.
 *
 * The record goes out through log.c as an INFO record whose source is
 * hl_log_record_source() (compared by pointer: no app chunk name is that
 * pointer), so it is written under the log lock, atomically with respect to
 * every other log record, and the installed callbacks (shared/cli_log.c)
 * print it bare. A level that hides INFO (`-l warn`) hides records too.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_LOG_RECORD_H
#define HL_SHARED_LOG_RECORD_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hull/shared/term_escape.h"   /* hl_utf8_seq_len */

#define HL_LOG_RECORD_MAX_BYTES  65536u   /* the JSON text, without the LF */
#define HL_LOG_RECORD_MAX_DEPTH  32
#define HL_LOG_RECORD_MAX_ITEMS  65536u

enum {
    HL_LOGREC_OK = 0,
    HL_LOGREC_E_SIZE,      /* past HL_LOG_RECORD_MAX_BYTES / _ITEMS */
    HL_LOGREC_E_DEPTH,
    HL_LOGREC_E_CYCLE,
    HL_LOGREC_E_SHAPE,     /* the record is not an object */
    HL_LOGREC_E_TYPE,      /* a value JSON cannot hold */
    HL_LOGREC_E_KEY,       /* a Lua object key that is not a string */
    HL_LOGREC_E_ACCESSOR,  /* a JS accessor property */
    HL_LOGREC_E_EXC,       /* a JS exception is pending (raise it as is) */
};

typedef struct {
    char  *buf;            /* caller's, at least cap + 1 bytes */
    size_t len, cap;
    size_t items;
    int    err;            /* sticky HL_LOGREC_E_* */
} HlLogRec;

static inline void hl_logrec_init(HlLogRec *r, char *buf, size_t cap)
{
    r->buf = buf;
    r->len = 0;
    r->cap = cap;
    r->items = 0;
    r->err = 0;
}

static inline const char *hl_logrec_strerror(int err)
{
    switch (err) {
    case HL_LOGREC_E_SIZE:
        return "record larger than 65536 bytes of JSON or 65536 values";
    case HL_LOGREC_E_DEPTH:    return "record nests deeper than 32";
    case HL_LOGREC_E_CYCLE:    return "record contains a cycle";
    case HL_LOGREC_E_SHAPE:    return "record must be an object";
    case HL_LOGREC_E_TYPE:
        return "record holds a value JSON cannot represent";
    case HL_LOGREC_E_KEY:
        return "record holds a table with a non-string key outside an array";
    case HL_LOGREC_E_ACCESSOR: return "record holds an accessor property";
    default:                   return "record could not be encoded";
    }
}

/* Fail @p r with @p err unless it already failed. Returns the error. */
static inline int hl_logrec_fail(HlLogRec *r, int err)
{
    if (!r->err) r->err = err;
    return r->err;
}

/* Count one value or key visited. 0, or -1 (E_SIZE) past the item cap. */
static inline int hl_logrec_item(HlLogRec *r)
{
    if (r->err) return -1;
    if (r->items >= HL_LOG_RECORD_MAX_ITEMS) {
        hl_logrec_fail(r, HL_LOGREC_E_SIZE);
        return -1;
    }
    r->items++;
    return 0;
}

static inline void hl_logrec_put(HlLogRec *r, const char *s, size_t n)
{
    if (r->err) return;
    if (n > r->cap - r->len) {
        hl_logrec_fail(r, HL_LOGREC_E_SIZE);
        return;
    }
    memcpy(r->buf + r->len, s, n);
    r->len += n;
}

/* A JSON string of the @p n bytes at @p s (any bytes: see the header). */
static inline void hl_logrec_string(HlLogRec *r, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)s;
    hl_logrec_put(r, "\"", 1);
    size_t run = 0;
    for (size_t i = 0; i < n && !r->err; ) {
        unsigned char c = p[i];
        char esc[6] = { '\\', 'u', '0', '0', 0, 0 };
        size_t elen = 6, step = 1;
        if (c >= 0x80) {
            size_t sl = hl_utf8_seq_len(p + i, n - i);
            if (sl == 2 && c == 0xC2 && p[i + 1] <= 0x9F) {   /* C1 */
                esc[4] = hex[p[i + 1] >> 4];
                esc[5] = hex[p[i + 1] & 15];
                step = 2;
            } else if (sl) {
                i += sl;
                continue;
            } else {                                         /* not UTF-8 */
                memcpy(esc, "\\ufffd", 6);
            }
        } else if (c == '"' || c == '\\') {
            esc[1] = (char)c;
            elen = 2;
        } else if (c == '\n') { esc[1] = 'n'; elen = 2; }
        else if (c == '\r')   { esc[1] = 'r'; elen = 2; }
        else if (c == '\t')   { esc[1] = 't'; elen = 2; }
        else if (c < 0x20 || c == 0x7f) {
            esc[4] = hex[c >> 4];
            esc[5] = hex[c & 15];
        } else {
            i++;
            continue;
        }
        if (i > run) hl_logrec_put(r, s + run, i - run);
        hl_logrec_put(r, esc, elen);
        i += step;
        run = i;
    }
    if (n > run) hl_logrec_put(r, s + run, n - run);
    hl_logrec_put(r, "\"", 1);
}

static inline void hl_logrec_int(HlLogRec *r, int64_t v)
{
    char b[32];
    int k = snprintf(b, sizeof b, "%lld", (long long)v);
    if (k > 0) hl_logrec_put(r, b, (size_t)k);
}

/* A finite double as the shortest of %.15g / %.16g / %.17g that reads back
 * as the same value; NaN and the infinities as null (as JSON.stringify). */
static inline void hl_logrec_double(HlLogRec *r, double d)
{
    if (!isfinite(d)) {
        hl_logrec_put(r, "null", 4);
        return;
    }
    char b[40];
    int k = 0;
    for (int prec = 15; prec <= 17; prec++) {
        k = snprintf(b, sizeof b, "%.*g", prec, d);
        if (k <= 0 || (size_t)k >= sizeof b) { hl_logrec_put(r, "null", 4); return; }
        if (strtod(b, NULL) == d) break;
    }
    hl_logrec_put(r, b, (size_t)k);
}

/* The source pointer that marks a record in a log.c event (ev->file ==
 * hl_log_record_source()). Defined in shared/cli_log.c. */
const char *hl_log_record_source(void);

/* Write the encoded record @p json (@p len bytes, a complete object made by
 * the writer above) as one line: through the terminal-safe JSON writer, then
 * log_log(LOG_INFO, hl_log_record_source(), ...) under the log lock. Returns
 * 0, or -1 when out of memory. Defined in shared/cli_log.c. */
int hl_log_record_emit(const char *json, size_t len);

#endif /* HL_SHARED_LOG_RECORD_H */
