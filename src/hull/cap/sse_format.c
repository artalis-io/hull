/*
 * sse_format.c - Server-Sent Events framing into a buffer (sse_format.h).
 *
 * Mirrors Keel's http_sse.c line by line: the same split (a line ends at LF,
 * at CR, or at CRLF taken as one break; a final break adds no empty line;
 * an empty text is one empty line) and the same fields.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/cap/sse_format.h"

#include <stdint.h>
#include <string.h>

int hl_sse_field_ok(const char *s, size_t len)
{
    if (!s) return len == 0;
    return memchr(s, '\n', len) == NULL && memchr(s, '\r', len) == NULL &&
           memchr(s, '\0', len) == NULL;
}

/* Add b to *acc, 0 on overflow. */
static int add(size_t *acc, size_t b)
{
    if (b > SIZE_MAX - *acc) return 0;
    *acc += b;
    return 1;
}

/* The lines of text, as Keel's batch_lines splits them: calls fn for each
 * (start, length). Returns 0 if fn did. */
typedef int (*LineFn)(void *ud, const char *p, size_t n);

static int each_line(const char *text, size_t len, LineFn fn, void *ud)
{
    if (len == 0) return fn(ud, "", 0);
    const char *p = text;
    const char *end = text + len;
    while (p < end) {
        const char *q = p;
        while (q < end && *q != '\n' && *q != '\r') q++;
        if (fn(ud, p, (size_t)(q - p)) != 0) return -1;
        if (q == end) break;
        if (*q == '\r' && q + 1 < end && q[1] == '\n') q++;
        p = q + 1;
    }
    return 0;
}

typedef struct {
    size_t prefix_len;
    size_t total;
    int    overflow;
} SizeAcc;

static int size_line(void *ud, const char *p, size_t n)
{
    (void)p;
    SizeAcc *a = (SizeAcc *)ud;
    if (!add(&a->total, a->prefix_len) || !add(&a->total, n) || !add(&a->total, 1))
        a->overflow = 1;
    return 0;
}

typedef struct {
    char       *out;
    size_t      at;
    const char *prefix;
    size_t      prefix_len;
} WriteAcc;

static int write_line(void *ud, const char *p, size_t n)
{
    WriteAcc *w = (WriteAcc *)ud;
    memcpy(w->out + w->at, w->prefix, w->prefix_len);
    w->at += w->prefix_len;
    if (n) memcpy(w->out + w->at, p, n);
    w->at += n;
    w->out[w->at++] = '\n';
    return 0;
}

size_t hl_sse_event_size(const char *name, size_t name_len,
                         const char *data, size_t data_len,
                         const char *id, size_t id_len)
{
    SizeAcc a = { 6, 0, 0 };   /* "data: " */
    if (name && (!add(&a.total, 7) || !add(&a.total, name_len) || !add(&a.total, 1)))
        return 0;
    if (id && (!add(&a.total, 4) || !add(&a.total, id_len) || !add(&a.total, 1)))
        return 0;
    (void)each_line(data, data_len, size_line, &a);
    if (a.overflow || !add(&a.total, 1)) return 0;   /* the blank line */
    return a.total;
}

size_t hl_sse_event_write(char *out,
                          const char *name, size_t name_len,
                          const char *data, size_t data_len,
                          const char *id, size_t id_len)
{
    WriteAcc w = { out, 0, "event: ", 7 };
    if (name) (void)write_line(&w, name, name_len);
    if (id) {
        w.prefix = "id: "; w.prefix_len = 4;
        (void)write_line(&w, id, id_len);
    }
    w.prefix = "data: "; w.prefix_len = 6;
    (void)each_line(data, data_len, write_line, &w);
    out[w.at++] = '\n';
    return w.at;
}

size_t hl_sse_comment_size(const char *text, size_t len)
{
    SizeAcc a = { 2, 0, 0 };   /* ": " */
    (void)each_line(text, len, size_line, &a);
    return a.overflow ? 0 : a.total;
}

size_t hl_sse_comment_write(char *out, const char *text, size_t len)
{
    WriteAcc w = { out, 0, ": ", 2 };
    (void)each_line(text, len, write_line, &w);
    return w.at;
}
