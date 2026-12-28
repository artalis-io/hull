/*
 * sse_format.h - Server-Sent Events framing into a buffer (res.stream's
 * event / comment, docs/design/gateway_server_gaps.md D1).
 *
 * The bytes are exactly what Keel's kl_http_sse_event / kl_http_sse_comment
 * write (vendor/keel/src/protocols/http/http_sse.c): a field per line, data
 * split on LF, CR and CRLF as an SSE parser splits, an event ended by a
 * blank line. Keel writes through the unbounded stream writer, so a bounded
 * stream (kl_http_response_stream_try_writev) formats here and admits the
 * result as one write. tests/hull/cap/test_sse_format.c checks the bytes
 * against Keel's for the same input.
 *
 * Pure: no allocation, no Keel, no runtime.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_CAP_SSE_FORMAT_H
#define HL_CAP_SSE_FORMAT_H

#include <stddef.h>

/* A single-line field (an event name or an id) is valid when it holds no
 * CR, LF or NUL: a line break would inject fields (Keel refuses it too),
 * and an id holding NUL is ignored by clients. 1 valid, 0 not. */
int hl_sse_field_ok(const char *s, size_t len);

/* The size of the event `event: name\nid: id\ndata: ...\n\n`. name / id
 * NULL omit the field. 0 on size overflow. The caller validates name and id
 * first (hl_sse_field_ok). */
size_t hl_sse_event_size(const char *name, size_t name_len,
                         const char *data, size_t data_len,
                         const char *id, size_t id_len);

/* Write the event into out (hl_sse_event_size bytes). Returns the bytes
 * written. */
size_t hl_sse_event_write(char *out,
                          const char *name, size_t name_len,
                          const char *data, size_t data_len,
                          const char *id, size_t id_len);

/* The size of the comment `: line\n` per line of text (no blank line). 0 on
 * size overflow. */
size_t hl_sse_comment_size(const char *text, size_t len);

/* Write the comment into out (hl_sse_comment_size bytes). Returns the bytes
 * written. */
size_t hl_sse_comment_write(char *out, const char *text, size_t len);

#endif /* HL_CAP_SSE_FORMAT_H */
