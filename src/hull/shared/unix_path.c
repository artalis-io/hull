/*
 * unix_path.c - the path rules every manifest-declared AF_UNIX socket shares.
 * See hull/shared/unix_path.h.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/unix_path.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define STATE_PREFIX "@state/"
#define STATE_PREFIX_LEN (sizeof STATE_PREFIX - 1)

static void set_why(char *why, size_t n, const char *msg)
{
    if (why && n) snprintf(why, n, "%s", msg);
}

/* The relative part of an entry: one or more components separated by single
 * '/', none empty, ".", ".." or holding a backslash; the first not ".hull"
 * in any case (the app's reserved directory, cap/fs_policy.c). With
 * @p wild, '*' is allowed only as a whole component; @p abs refuses one as
 * the first component of an absolute entry (its fixed prefix would be "/"). */
static int rel_valid(const char *rel, int wild, int abs, char *why, size_t n)
{
    if (!*rel) { set_why(why, n, "an empty path"); return 0; }
    if (rel[0] == '/') { set_why(why, n, "a doubled '/'"); return 0; }
    const char *p = rel;
    int first = 1;
    while (*p) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == 0) { set_why(why, n, "an empty path component"); return 0; }
        if ((len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) {
            set_why(why, n, "a '.' or '..' component");
            return 0;
        }
        if (memchr(p, '\\', len)) { set_why(why, n, "a backslash"); return 0; }
        if (first && len == 5 && strncasecmp(p, ".hull", 5) == 0) {
            set_why(why, n, "the reserved .hull directory");
            return 0;
        }
        if (wild && memchr(p, '*', len)) {
            if (len != 1) {
                set_why(why, n, "a '*' that is not a whole path component");
                return 0;
            }
            if (first && abs) {
                set_why(why, n, "a '*' directly under /");
                return 0;
            }
            if (!e) {
                set_why(why, n, "a '*' as the socket's own name");
                return 0;
            }
        }
        first = 0;
        if (!e) break;
        p = e + 1;
        if (!*p) { set_why(why, n, "a trailing '/'"); return 0; }
    }
    return 1;
}

int hl_unix_entry_valid(const char *entry, unsigned flags, char *why, size_t why_size)
{
    if (!entry || !*entry) { set_why(why, why_size, "an empty entry"); return 0; }
    if (strlen(entry) >= HL_UNIX_PATH_MAX) {
        set_why(why, why_size, "longer than a socket path can be");
        return 0;
    }
    for (const unsigned char *c = (const unsigned char *)entry; *c; c++) {
        if (*c < 0x20 || *c == 0x7f) {
            set_why(why, why_size, "a control character");
            return 0;
        }
        if ((flags & HL_UNIX_ENTRY_WILDCARD) && *c == '"') {
            set_why(why, why_size, "a '\"'");
            return 0;
        }
    }
    int wild = (flags & HL_UNIX_ENTRY_WILDCARD) != 0;
    if (entry[0] == '/')
        return rel_valid(entry + 1, wild, 1, why, why_size);
    if (entry[0] == '@') {
        if (strncmp(entry, STATE_PREFIX, STATE_PREFIX_LEN) != 0) {
            set_why(why, why_size, "an '@' root other than @state/");
            return 0;
        }
        return rel_valid(entry + STATE_PREFIX_LEN, wild, 0, why, why_size);
    }
    return rel_valid(entry, wild, 0, why, why_size);
}

/* The offset of the first "*" component of @p s, or -1. */
static long wildcard_at(const char *s)
{
    for (const char *p = s; (p = strchr(p, '*')) != NULL; p++) {
        int start = p == s || p[-1] == '/';
        int end = p[1] == '\0' || p[1] == '/';
        if (start && end) return (long)(p - s);
    }
    return -1;
}

int hl_unix_entry_has_wildcard(const char *entry)
{
    return entry && wildcard_at(entry) >= 0;
}

int hl_unix_entry_resolve(const char *entry, const char *app_real,
                          const char *state_real, char *out,
                          unsigned short *root_len, const char *what,
                          char *err, size_t err_size)
{
    const char *root = NULL, *rel = entry;
    if (entry[0] == '@') {
        if (!state_real) {
            snprintf(err, err_size, "%s: \"%s\" needs a state directory (manifest "
                     "state = { name = ... })", what, entry);
            return -1;
        }
        root = state_real;
        rel = entry + STATE_PREFIX_LEN;
    } else if (entry[0] != '/') {
        if (!app_real) {
            snprintf(err, err_size, "%s: \"%s\": the app directory cannot be "
                     "resolved", what, entry);
            return -1;
        }
        root = app_real;
    }
    int n = root ? snprintf(out, HL_UNIX_PATH_MAX, "%s/%s", root, rel)
                 : snprintf(out, HL_UNIX_PATH_MAX, "%s", entry);
    if (n < 0 || n >= HL_UNIX_PATH_MAX) {
        snprintf(err, err_size, "%s: \"%s\" resolves to a path longer than a "
                 "socket path can be (%d bytes)", what, entry, HL_UNIX_PATH_MAX - 1);
        return -1;
    }
    if (root) {
        *root_len = (unsigned short)strlen(root);
    } else {
        /* An absolute entry: its leaf alone, or - with a wildcard - every
         * component from the first "*" on (the part the app chooses). */
        long w = wildcard_at(out);
        *root_len = w > 1 ? (unsigned short)(w - 1) : 0;
    }
    return 0;
}

int hl_unix_path_ok(const char *path, size_t root_len)
{
    if (!path) return 0;
    size_t plen = strlen(path);
    if (plen >= HL_UNIX_PATH_MAX || root_len > plen) return 0;
    char buf[HL_UNIX_PATH_MAX];
    memcpy(buf, path, plen + 1);
    struct stat st;
    /* Below the root: every component, the leaf last. An absolute entry: the
     * leaf only. */
    size_t start = root_len ? root_len : plen;
    for (size_t k = start + 1; k <= plen; k++) {
        if (path[k] != '/' && path[k] != '\0') continue;
        buf[k] = '\0';
        if (lstat(buf, &st) != 0) return errno == ENOENT ? 1 : 0;
        if (S_ISLNK(st.st_mode)) return 0;
        if (path[k] == '\0') return S_ISSOCK(st.st_mode);
        if (!S_ISDIR(st.st_mode)) return 0;
        buf[k] = '/';
    }
    if (root_len == 0) {
        if (lstat(path, &st) != 0) return errno == ENOENT ? 1 : 0;
        return !S_ISLNK(st.st_mode) && S_ISSOCK(st.st_mode);
    }
    return 0;
}

/* Split off the form: 0 absolute, 1 "@state/", 2 app-relative; *rest the
 * components that follow. */
static int entry_form(const char *s, const char **rest)
{
    if (s[0] == '/') { *rest = s + 1; return 0; }
    if (strncmp(s, STATE_PREFIX, STATE_PREFIX_LEN) == 0) {
        *rest = s + STATE_PREFIX_LEN;
        return 1;
    }
    *rest = s;
    return 2;
}

int hl_unix_pattern_match(const char *pattern, const char *path)
{
    if (!pattern || !path) return 0;
    if (!hl_unix_entry_valid(path, 0, NULL, 0) || strchr(path, '*') ||
        strchr(path, '"'))
        return 0;
    const char *pr, *qr;
    if (entry_form(pattern, &pr) != entry_form(path, &qr)) return 0;
    for (;;) {
        size_t pl = strcspn(pr, "/"), ql = strcspn(qr, "/");
        if (pl == 1 && pr[0] == '*') {
            if (ql == 0 || qr[0] == '.') return 0;
        } else if (pl != ql || memcmp(pr, qr, pl) != 0) {
            return 0;
        }
        pr += pl;
        qr += ql;
        if (!*pr || !*qr) return !*pr && !*qr;
        pr++;
        qr++;
    }
}
