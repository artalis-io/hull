/*
 * fuzz_unix_match.c: libFuzzer harness for the net.unix_socket.paths entry rules and
 * wildcard matcher (shared/unix_path.h, hull/net/unix-socket).
 *
 * The app names the socket it dials; hl_unix_pattern_match decides which
 * manifest entry admits it. Input is "pattern \0 path" (halves when there is
 * no NUL). Oracles, not only no-crash:
 *   - an independent reference matcher agrees on every input;
 *   - a match never admits a path with an empty, ".", ".." or dot-leading
 *     component in a "*" position, nor one of a different length or form;
 *   - a valid entry resolves within HL_UNIX_PATH_MAX, and its check prefix
 *     lies inside the resolved path and ends at a component boundary
 *     before the first "*".
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/unix_path.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* The reference: split both on '/', compare piecewise. */
static int ref_valid_path(const char *s)
{
    if (!*s || strlen(s) >= HL_UNIX_PATH_MAX) return 0;
    for (const unsigned char *c = (const unsigned char *)s; *c; c++)
        if (*c < 0x20 || *c == 0x7f || *c == '\\' || *c == '*' || *c == '"') return 0;
    const char *r = s;
    if (s[0] == '/') r = s + 1;
    else if (strncmp(s, "@state/", 7) == 0) r = s + 7;
    else if (s[0] == '@') return 0;
    if (!*r) return 0;
    int first = 1;
    for (const char *p = r;;) {
        size_t n = strcspn(p, "/");
        if (n == 0) return 0;
        if ((n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (first && n == 5 && strncasecmp(p, ".hull", 5) == 0) return 0;
        first = 0;
        if (!p[n]) return 1;
        p += n + 1;
    }
}

static int ref_form(const char *s, const char **rest)
{
    if (s[0] == '/') { *rest = s + 1; return 0; }
    if (strncmp(s, "@state/", 7) == 0) { *rest = s + 7; return 1; }
    *rest = s;
    return 2;
}

static int ref_match(const char *pat, const char *path)
{
    if (!ref_valid_path(path)) return 0;
    const char *a, *b;
    if (ref_form(pat, &a) != ref_form(path, &b)) return 0;
    for (;;) {
        size_t na = strcspn(a, "/"), nb = strcspn(b, "/");
        if (na == 1 && a[0] == '*') {
            if (nb == 0 || b[0] == '.') return 0;
        } else if (na != nb || memcmp(a, b, na) != 0) {
            return 0;
        }
        if (!a[na] || !b[nb]) return !a[na] && !b[nb];
        a += na + 1;
        b += nb + 1;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    const uint8_t *nul = size ? memchr(data, 0, size) : NULL;
    size_t plen = nul ? (size_t)(nul - data) : size / 2;
    size_t qstart = nul ? plen + 1 : plen;
    size_t qlen = size > qstart ? size - qstart : 0;
    char *pat = malloc(plen + 1), *path = malloc(qlen + 1);
    if (!pat || !path) { free(pat); free(path); return 0; }
    memcpy(pat, data, plen);
    pat[plen] = '\0';
    memcpy(path, data + qstart, qlen);
    path[qlen] = '\0';

    int got = hl_unix_pattern_match(pat, path);
    if (got != ref_match(pat, path)) abort();
    if (got) {
        /* Same number of components, never a dot-leading one in a '*'. */
        const char *a, *b;
        ref_form(pat, &a);
        ref_form(path, &b);
        for (;;) {
            size_t na = strcspn(a, "/"), nb = strcspn(b, "/");
            if (na == 1 && a[0] == '*' && (nb == 0 || b[0] == '.')) abort();
            if (!a[na] || !b[nb]) { if (a[na] || b[nb]) abort(); break; }
            a += na + 1;
            b += nb + 1;
        }
    }

    char why[64];
    for (unsigned flags = 0; flags <= HL_UNIX_ENTRY_WILDCARD; flags++) {
        if (!hl_unix_entry_valid(pat, flags, why, sizeof why)) continue;
        char out[HL_UNIX_PATH_MAX];
        unsigned short root_len = 0;
        char err[256];
        if (hl_unix_entry_resolve(pat, "/app", "/state", out, &root_len, "fuzz",
                                  err, sizeof err) != 0)
            continue;
        size_t ol = strlen(out);
        if (ol >= HL_UNIX_PATH_MAX || root_len > ol) abort();
        if (root_len && out[root_len] != '/') abort();
        if (flags && pat[0] == '/' && hl_unix_entry_has_wildcard(pat)) {
            /* The check prefix stops before the first "*" component. */
            if (root_len == 0) abort();
            if (!(out[root_len + 1] == '*' &&
                  (out[root_len + 2] == '/' || out[root_len + 2] == '\0')))
                abort();
            for (size_t k = 0; k + 1 < root_len; k++)
                if (out[k] == '/' && out[k + 1] == '*' &&
                    (out[k + 2] == '/' || out[k + 2] == '\0'))
                    abort();
        }
    }
    free(pat);
    free(path);
    return 0;
}
