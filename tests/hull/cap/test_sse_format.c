/*
 * test_sse_format.c - cap/sse_format.c: byte conformance with Keel's
 * kl_http_sse_event / kl_http_sse_comment, field validation.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/cap/sse_format.h"

#include <keel/http_sse.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Keel's writer, captured: KlHttpSse is public (write_fn / write_ctx), and
 * Keel's own tests drive it the same way. */
typedef struct {
    char   buf[8192];
    size_t len;
} Cap;

static int cap_write(void *ctx, const char *data, size_t len)
{
    Cap *c = (Cap *)ctx;
    if (c->len + len > sizeof c->buf) return -1;
    memcpy(c->buf + c->len, data, len);
    c->len += len;
    return 0;
}

static void keel_event(Cap *c, const char *name, const char *data, size_t dlen,
                       const char *id)
{
    KlHttpSse sse = { 0 };
    sse.write_fn = cap_write;
    sse.write_ctx = c;
    c->len = 0;
    if (kl_http_sse_event(&sse, name, data, dlen, id) != 0) c->len = (size_t)-1;
}

static void keel_comment(Cap *c, const char *text, size_t len)
{
    KlHttpSse sse = { 0 };
    sse.write_fn = cap_write;
    sse.write_ctx = c;
    c->len = 0;
    if (kl_http_sse_comment(&sse, text, len) != 0) c->len = (size_t)-1;
}

/* 1 if Hull's event bytes equal Keel's for this input. */
static int event_matches(const char *name, const char *data, size_t dlen,
                         const char *id)
{
    Cap k;
    keel_event(&k, name, data, dlen, id);
    if (k.len == (size_t)-1) return 0;
    size_t nl = name ? strlen(name) : 0, il = id ? strlen(id) : 0;
    size_t n = hl_sse_event_size(name, nl, data, dlen, id, il);
    if (n != k.len) return 0;
    char *out = malloc(n ? n : 1);
    size_t w = hl_sse_event_write(out, name, nl, data, dlen, id, il);
    int ok = w == n && memcmp(out, k.buf, n) == 0;
    free(out);
    return ok;
}

static int comment_matches(const char *text, size_t len)
{
    Cap k;
    keel_comment(&k, text, len);
    if (k.len == (size_t)-1) return 0;
    size_t n = hl_sse_comment_size(text, len);
    if (n != k.len) return 0;
    char *out = malloc(n ? n : 1);
    size_t w = hl_sse_comment_write(out, text, len);
    int ok = w == n && memcmp(out, k.buf, n) == 0;
    free(out);
    return ok;
}

UTEST(sse_format, events_match_keel)
{
    static const char *const data[] = {
        "", "hello", "a\nb", "a\rb", "a\r\nb", "a\n", "\n", "\r", "\r\n",
        "\n\n", "\r\r", "a\n\nb", "a\r\n\r\nb", "\r\n\n", "x\ry\nz\r\nw",
    };
    for (size_t i = 0; i < sizeof data / sizeof data[0]; i++) {
        size_t dl = strlen(data[i]);
        EXPECT_TRUE(event_matches(NULL, data[i], dl, NULL));
        EXPECT_TRUE(event_matches("update", data[i], dl, NULL));
        EXPECT_TRUE(event_matches(NULL, data[i], dl, "42"));
        EXPECT_TRUE(event_matches("e", data[i], dl, ""));
        EXPECT_TRUE(comment_matches(data[i], dl));
    }
}

/* The whole small space of line-break mixtures, deterministically: every
 * string of length 0..7 over {a, LF, CR}, as data and as a comment. */
UTEST(sse_format, exhaustive_line_breaks_match_keel)
{
    static const char alpha[] = { 'a', '\n', '\r' };
    char buf[8];
    for (size_t len = 0; len <= 7; len++) {
        size_t total = 1;
        for (size_t k = 0; k < len; k++) total *= 3;
        for (size_t v = 0; v < total; v++) {
            size_t x = v;
            for (size_t k = 0; k < len; k++) { buf[k] = alpha[x % 3]; x /= 3; }
            ASSERT_TRUE(event_matches("n", buf, len, "i"));
            ASSERT_TRUE(comment_matches(buf, len));
        }
    }
}

/* Data with a NUL is data: framed as Keel frames it. */
UTEST(sse_format, nul_in_data_passes)
{
    static const char d[] = { 'a', '\0', 'b' };
    EXPECT_TRUE(event_matches(NULL, d, sizeof d, NULL));
}

UTEST(sse_format, field_validation)
{
    EXPECT_TRUE(hl_sse_field_ok("update", 6));
    EXPECT_TRUE(hl_sse_field_ok("", 0));
    EXPECT_FALSE(hl_sse_field_ok("a\nb", 3));
    EXPECT_FALSE(hl_sse_field_ok("a\rb", 3));
    EXPECT_FALSE(hl_sse_field_ok("a\0b", 3));
    /* Keel refuses a line break in a name or id the same way. */
    Cap k;
    keel_event(&k, "a\nb", "x", 1, NULL);
    EXPECT_EQ(k.len, (size_t)-1);
    keel_event(&k, NULL, "x", 1, "a\rb");
    EXPECT_EQ(k.len, (size_t)-1);
}

/* A size that cannot be represented is 0. Only the name's length is used
 * (the name is not scanned), so no memory past the arguments is read. */
UTEST(sse_format, size_overflow_is_zero)
{
    EXPECT_EQ(hl_sse_event_size("n", SIZE_MAX - 3, "x", 1, NULL, 0), (size_t)0);
    EXPECT_EQ(hl_sse_event_size(NULL, 0, "x", 1, "i", SIZE_MAX - 2), (size_t)0);
}

UTEST_MAIN()
