/*
 * http_unix.c - the AF_UNIX sockets an app may dial with an http+unix:// URL
 * (#1228). See hull/shared/http_unix.h.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/http_unix.h"
#include "hull/shared/unix_path.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int hl_http_unix_entry_valid(const char *entry, char *why, size_t why_size)
{
    return hl_unix_entry_valid(entry, 0, why, why_size);
}

int hl_http_unix_resolve(HlHttpUnixSet *out, const char *const *entries, int count,
                         const char *app_dir, const char *state_dir,
                         char *err, size_t err_size)
{
    memset(out, 0, sizeof *out);
    if (count < 0 || count > HL_HTTP_UNIX_MAX) {
        snprintf(err, err_size, "http.unix_sockets: more than %d entries",
                 HL_HTTP_UNIX_MAX);
        return -1;
    }
    char app_real[PATH_MAX], state_real[PATH_MAX];
    int have_app = app_dir && realpath(app_dir, app_real) != NULL;
    int have_state = state_dir && state_dir[0] && realpath(state_dir, state_real) != NULL;
    for (int i = 0; i < count; i++) {
        const char *e = entries[i];
        char why[64];
        if (!hl_http_unix_entry_valid(e, why, sizeof why)) {
            snprintf(err, err_size, "http.unix_sockets: \"%s\" holds %s", e ? e : "", why);
            return -1;
        }
        if (hl_unix_entry_resolve(e, have_app ? app_real : NULL,
                                  have_state ? state_real : NULL, out->resolved[i],
                                  &out->root_len[i], "http.unix_sockets",
                                  err, err_size) != 0)
            return -1;
        out->declared[i] = e;
    }
    out->count = count;
    return 0;
}

int hl_http_unix_find(const HlHttpUnixSet *set, const char *unix_path)
{
    if (!set || !unix_path) return -1;
    for (int i = 0; i < set->count; i++)
        if ((set->declared[i] && strcmp(set->declared[i], unix_path) == 0) ||
            strcmp(set->resolved[i], unix_path) == 0)
            return i;
    return -1;
}

int hl_http_unix_path_ok(const HlHttpUnixSet *set, int i)
{
    if (!set || i < 0 || i >= set->count) return 0;
    return hl_unix_path_ok(set->resolved[i], set->root_len[i]);
}

static int unreserved(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
}

char *hl_http_unix_rewrite(const HlHttpUnixSet *set, int i, const char *url)
{
    if (!set || i < 0 || i >= set->count || !url) return NULL;
    const char *sep = strstr(url, "://");
    if (!sep) return NULL;
    const char *auth = sep + 3;
    size_t alen = strcspn(auth, "/?#");
    const char *rest = auth + alen;
    const char *path = set->resolved[i];
    size_t plen = strlen(path);
    size_t scheme_len = (size_t)(auth - url);
    size_t rest_len = strlen(rest);
    if (rest_len > SIZE_MAX / 2) return NULL;
    char *out = malloc(scheme_len + plen * 3 + rest_len + 1);
    if (!out) return NULL;
    memcpy(out, url, scheme_len);
    char *w = out + scheme_len;
    static const char hex[] = "0123456789ABCDEF";
    for (size_t k = 0; k < plen; k++) {
        unsigned char c = (unsigned char)path[k];
        if (unreserved(c)) {
            *w++ = (char)c;
        } else {
            *w++ = '%';
            *w++ = hex[c >> 4];
            *w++ = hex[c & 15];
        }
    }
    memcpy(w, rest, rest_len + 1);
    return out;
}
