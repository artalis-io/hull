/* WHATWG UTF-8 decoder, shared by JS and Lua. SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef HL_UTF8_DECODER_H
#define HL_UTF8_DECODER_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HL_DECODE_LIMIT (16u * 1024u * 1024u)

typedef struct {
    size_t consumed, written;
    bool seen, failed;
} HlDecoded;

/* Return the number of bytes consumed by one scalar or one error.
 * Zero means wait for more bytes. Never consume a bad continuation. */
static inline size_t hl_utf8_prefix(const uint8_t *p, size_t n, bool stream, bool *bad)
{
    uint8_t b = p[0];
    *bad = false;
    if (b < 0x80) return 1;
    if (b < 0xc2 || b > 0xf4) {
        *bad = true;
        return 1;
    }
    size_t width = b < 0xe0 ? 2 : b < 0xf0 ? 3 : 4;
    uint8_t lo = b == 0xe0 ? 0xa0 : b == 0xf0 ? 0x90 : 0x80;
    uint8_t hi = b == 0xed ? 0x9f : b == 0xf4 ? 0x8f : 0xbf;
    for (size_t i = 1; i < width; ++i) {
        if (i == n) {
            if (stream) return 0;
            *bad = true;
            return n;
        }
        if (p[i] < lo || p[i] > hi) {
            *bad = true;
            return i;
        }
        lo = 0x80;
        hi = 0xbf;
    }
    return width;
}

/* Input includes any queued bytes. Output has room for 3*n bytes.
 * Serialization (including BOM handling) occurs only on a successful call. */
static inline HlDecoded hl_utf8_decode(const uint8_t *in, size_t n, uint8_t *out,
                                       bool stream, bool fatal, bool ignore_bom, bool seen)
{
    HlDecoded r = {0, 0, seen, false};
    while (r.consumed < n) {
        const uint8_t *p = in + r.consumed;
        bool bad;
        size_t width = hl_utf8_prefix(p, n - r.consumed, stream, &bad);
        if (!width) break;
        r.consumed += width;
        if (bad && fatal) {
            r.failed = true;
            r.consumed = n; /* Fatal errors reset the decoder, even when streaming. */
            r.seen = false;
            r.written = 0;
            break;
        }
        if (bad) {
            memcpy(out + r.written, "\xef\xbf\xbd", 3);
            r.written += 3;
        } else if (r.seen || ignore_bom || width != 3 || memcmp(p, "\xef\xbb\xbf", 3)) {
            memcpy(out + r.written, p, width);
            r.written += width;
        }
        r.seen = true;
    }
    return r;
}
#endif
