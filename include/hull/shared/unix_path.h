/*
 * unix_path.h - the path rules every manifest-declared AF_UNIX socket shares
 * (http.unix_sockets, shared/http_unix.h; net.unix_socket.paths, cap/unix_sock.h).
 *
 * An entry is one of:
 *   "/abs/path.sock"     an absolute path, used as given;
 *   "@state/<rel>"       under the app's state directory (shared/state_dir.h);
 *   "<rel>"              under the app directory.
 * <rel> is one or more non-empty components with no "." or "..", no
 * backslash, and a first component that is not ".hull" (any case).
 *
 * With HL_UNIX_ENTRY_WILDCARD an entry may also hold a component that is
 * exactly "*": it stands for ONE path component (hl_unix_pattern_match),
 * never a partial name, and never "/" or ".." - a name the app supplies
 * that starts with '.' or holds '*' matches no wildcard. Such an entry may
 * not hold '"' either (the macOS kernel grant writes it into a regex).
 *
 * Resolution (hl_unix_entry_resolve) and the dial-time check
 * (hl_unix_path_ok) are the same for both users: below the entry's root (the
 * app or state directory, realpath'd; for an absolute entry with a
 * wildcard, the fixed prefix before the first "*") no component may be a
 * symbolic link, an absolute entry's leaf may not be one, and a leaf that
 * exists must be a socket.
 *
 * Base-resident (rides CAP_OBJS); libc only.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_UNIX_PATH_H
#define HL_SHARED_UNIX_PATH_H

#include <stddef.h>

/* sun_path is 104 bytes on macOS and the BSDs, 108 on Linux: the smaller one,
 * NUL included, so a path that resolves fits everywhere. */
#define HL_UNIX_PATH_MAX 104

/* hl_unix_entry_valid flags. */
#define HL_UNIX_ENTRY_WILDCARD 1u   /* a component may be exactly "*" */

/* 1 when @p entry is a well-formed entry; else 0 with a short reason in
 * @p why (may be NULL). Shape only: nothing on disk. */
int hl_unix_entry_valid(const char *entry, unsigned flags, char *why, size_t why_size);

/* 1 when @p entry holds a "*" component. */
int hl_unix_entry_has_wildcard(const char *entry);

/* Resolve the well-formed @p entry into @p out (HL_UNIX_PATH_MAX bytes):
 * an absolute entry as given, "@state/<rel>" under @p state_real, "<rel>"
 * under @p app_real (both already realpath'd; NULL = not available).
 * *root_len gets the length of the prefix of @p out below which no component
 * may be a symbolic link (0 for an absolute entry without a wildcard, whose
 * leaf alone is checked). -1 with a message (prefixed "@p what: ") in
 * @p err when the entry names a root that is not available or resolves past
 * HL_UNIX_PATH_MAX; 0 otherwise. */
int hl_unix_entry_resolve(const char *entry, const char *app_real,
                          const char *state_real, char *out,
                          unsigned short *root_len, const char *what,
                          char *err, size_t err_size);

/* 1 when the resolved @p path may be dialled now: no symbolic link below
 * @p root_len (or, when 0, at its leaf), and its leaf, if it exists, a
 * socket. A component that does not exist ends the walk (the connect then
 * fails with ENOENT). */
int hl_unix_path_ok(const char *path, size_t root_len);

/* 1 when @p path names a socket @p pattern admits: both in the same form
 * (absolute, "@state/" or app-relative), the same number of components,
 * each equal, or a "*" in @p pattern against a component of @p path that
 * is non-empty, does not start with '.', and holds no '*'. @p path must
 * itself be a well-formed entry without a wildcard; anything else is 0. */
int hl_unix_pattern_match(const char *pattern, const char *path);

#endif /* HL_SHARED_UNIX_PATH_H */
