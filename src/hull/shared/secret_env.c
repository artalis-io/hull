/*
 * secret_env.c - the manifest's declared secrets, out of the environment (H9).
 * See include/hull/shared/secret_env.h.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "hull/shared/secret_env.h"
#include "hull/utils/secure_zero.h"
#include "hull/host_match.h"
#include "sh_seal_arena.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct { const char *name; const char *value; } SecretEntry;

static ShSealArena   g_arena;
static SecretEntry  *g_entries;
static int           g_count;
static int           g_captured;

int hl_secret_env_capture(const char *const *names, int count)
{
    if (g_captured) return 0;
    if (!names || count <= 0) { g_captured = 1; return 0; }

    /* Size: the table plus every name and value, NUL-terminated. */
    size_t bytes = (size_t)count * sizeof(SecretEntry) + 64;
    for (int i = 0; i < count; i++) {
        if (!names[i]) continue;
        const char *v = getenv(names[i]);
        bytes += strlen(names[i]) + 1 + (v ? strlen(v) + 1 : 0) + 16;
    }
    if (sh_seal_arena_init(&g_arena, bytes, "secret_env") != 0)
        return -1;
#ifdef MADV_DONTDUMP
    /* Not in a core file, whatever RLIMIT_CORE an operator set. */
    (void)madvise(g_arena.base, g_arena.capacity, MADV_DONTDUMP);
#endif
    SecretEntry *t = sh_seal_arena_alloc(&g_arena, (size_t)count * sizeof(SecretEntry),
                                         _Alignof(SecretEntry));
    if (!t) { sh_seal_arena_destroy(&g_arena); return -1; }
    int n = 0;
    for (int i = 0; i < count; i++) {
        const char *nm = names[i];
        if (!nm) continue;
        const char *v = getenv(nm);
        if (!v) continue;
        t[n].name  = sh_seal_arena_strdup(&g_arena, nm);
        t[n].value = sh_seal_arena_strdup(&g_arena, v);
        if (!t[n].name || !t[n].value) { sh_seal_arena_destroy(&g_arena); return -1; }
        n++;
    }
    if (sh_seal_arena_seal(&g_arena) != 0) {
        sh_seal_arena_destroy(&g_arena);
        return -1;
    }
    g_entries = t;
    g_count = n;
    g_captured = 1;
    hl_host_match_set_env_lookup(hl_secret_env_get);

    /* Now scrub: overwrite each value inside the environment block (the
     * string getenv returns is the process's own block, which a dump or an
     * in-process leak of it would carry even after unsetenv) and unset it. */
    for (int i = 0; i < n; i++) {
        char *v = getenv(g_entries[i].name);
        if (v) hl_secure_zero(v, strlen(v));
        unsetenv(g_entries[i].name);
    }
    return 0;
}

const char *hl_secret_env_get(const char *name)
{
    if (!name) return NULL;
    for (int i = 0; i < g_count; i++)
        if (strcmp(g_entries[i].name, name) == 0)
            return g_entries[i].value;
    return getenv(name);
}

int hl_secret_env_count(void)
{
    return g_count;
}
