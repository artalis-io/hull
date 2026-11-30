/*
 * test_fs_policy.c - hull.fs path-authorization policy core.
 *
 * Pure compile + select over a real fixture tree: grant parse (incl. rejections),
 * the four entry kinds (SUBTREE/EXACT/CREATE/PATTERN), deterministic most-specific
 * selection + shadowing, dedup/conflict, compile-time symlink refusal, the
 * PATTERN acceptance matrix, INIT/idempotent free, and allocator-leak accounting.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#if defined(__linux__) && !defined(_XOPEN_SOURCE)
# define _XOPEN_SOURCE 700
#endif

#include "utest.h"
#include "hull/cap/fs_policy.h"
#include "hull/shared/state_dir.h"
#include "hull/cap/fs_resolve.h"
#include "hull/utils/alloc.h"
#include "hull/shared/host.h"   /* hl_host_test_force_windows */
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../test_tmpdir.h"
#include "hull/cap/policy_seal.h"
#include "hull/cap/fs.h"
#include "hull/cap/env.h"
#include "hull/runtime.h"
#include "hull/cap/db_registry.h"
#include "hull/manifest.h"
#include <sh_seal_arena.h>
#include <signal.h>
#include <sys/wait.h>

static char base[256];

static void setup(void) { hl_test_path(base, sizeof(base), "hull_pol_%d", (int)getpid()); mkdir(base, 0755); }
static int rm_entry(const char *p, const struct stat *sb, int t, struct FTW *f)
{ (void)sb; (void)t; (void)f; return remove(p); }
static void teardown(void) { if (nftw(base, rm_entry, 16, FTW_DEPTH | FTW_PHYS) != 0 && errno != ENOENT) {} }

static void mk_dir(const char *rel)  { char p[512]; snprintf(p, sizeof(p), "%s/%s", base, rel); mkdir(p, 0755); }
static void mk_file(const char *rel) { char p[512]; snprintf(p, sizeof(p), "%s/%s", base, rel);
    FILE *f = fopen(p, "wb"); if (f) { fputs("x", f); fclose(f); } }
static void mk_link(const char *target, const char *rel)
{ char p[512]; snprintf(p, sizeof(p), "%s/%s", base, rel); unlink(p); symlink(target, p); }

static void build_tree(void)
{
    mk_file("data.bin"); mk_file("sibling.bin"); mk_file("secret.txt");
    mk_dir("data"); mk_dir("data/private"); mk_dir("data/sub"); mk_dir("database");
    mk_file("data/a.csv"); mk_file("data/a.txt"); mk_file("data/.csv");
    mk_file("data/sub/a.csv"); mk_file("data/private/p.txt");
    mk_dir("logs"); mk_dir("logs/2026"); mk_file("logs/2026/a.txt");
    mk_link("data", "linkdir");            /* symlink -> real dir (compile-refusal case) */
    mk_link("secret.txt", "data/link.csv");/* pattern-matching symlink (runtime-refusal) */
}

/* Compile a policy from raw grant-string arrays; grants are freed here (compile
 * deep-copies). Returns compile rc; on success caller frees *out. */
static int build_policy(HlAllocator *a, const char **rd, size_t rn,
                        const char **wr, size_t wn, HlFsPolicy *out, const char **err)
{
    HlFsGrant rg[16], wg[16];
    size_t ri = 0, wi = 0;
    int rc = -1;
    const char *e = "?";
    for (; ri < rn; ri++) if (hl_fs_grant_parse(rd[ri], strlen(rd[ri]), a, &rg[ri], &e) != 0) goto cleanup;
    for (; wi < wn; wi++) if (hl_fs_grant_parse(wr[wi], strlen(wr[wi]), a, &wg[wi], &e) != 0) goto cleanup;
    rc = hl_fs_policy_compile(base, a, rg, rn, wg, wn, out, &e);
cleanup:
    for (size_t i = 0; i < ri; i++) hl_fs_grant_free(&rg[i]);
    for (size_t i = 0; i < wi; i++) hl_fs_grant_free(&wg[i]);
    if (err) *err = e;
    return rc;
}

/* ── grant parse: acceptance + rejections ────────────────────────────────────── */
UTEST(fs_policy, parse_ok_and_rejections)
{
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsGrant g = HL_FS_GRANT_INIT; const char *err = NULL;

    ASSERT_EQ(0, hl_fs_grant_parse("data/a.csv", 10, &a, &g, &err));
    ASSERT_EQ((size_t)2, g.n); ASSERT_EQ((size_t)2, g.first_pattern);   /* pure literal */
    ASSERT_EQ(0, g.directory_intent);
    hl_fs_grant_free(&g);

    ASSERT_EQ(0, hl_fs_grant_parse("uploads/", 8, &a, &g, &err));
    ASSERT_EQ((size_t)1, g.n); ASSERT_EQ(1, g.directory_intent);        /* trailing slash */
    hl_fs_grant_free(&g);

    ASSERT_EQ(0, hl_fs_grant_parse("data/*.csv", 10, &a, &g, &err));
    ASSERT_EQ((size_t)2, g.n); ASSERT_EQ((size_t)1, g.first_pattern);   /* pattern tail */
    hl_fs_grant_free(&g);

    /* rejections */
    /* an absolute grant parses (read only, checked at compile) */
    ASSERT_EQ(0, hl_fs_grant_parse("/etc/passwd", 11, &a, &g, &err));
    ASSERT_EQ(HL_FS_ROOT_ABSOLUTE, g.state); ASSERT_EQ((size_t)2, g.n);
    hl_fs_grant_free(&g);
    ASSERT_EQ(-1, hl_fs_grant_parse("/", 1, &a, &g, &err));            ASSERT_STREQ("too_broad", err);
    ASSERT_EQ(-1, hl_fs_grant_parse("/a/*/b", 6, &a, &g, &err));       ASSERT_STREQ("unsupported_pattern", err);
    ASSERT_EQ(-1, hl_fs_grant_parse("\\x", 2, &a, &g, &err));          ASSERT_STREQ("invalid_path", err);
    ASSERT_EQ(-1, hl_fs_grant_parse("a/../b", 6, &a, &g, &err));       ASSERT_STREQ("invalid_path", err);
    ASSERT_EQ(-1, hl_fs_grant_parse("", 0, &a, &g, &err));             ASSERT_STREQ("invalid_path", err);
    ASSERT_EQ(-1, hl_fs_grant_parse("data\0/x", 7, &a, &g, &err));     ASSERT_STREQ("invalid_path", err); /* embedded NUL */
    ASSERT_EQ(-1, hl_fs_grant_parse("a/b?c", 5, &a, &g, &err));        ASSERT_STREQ("unsupported_pattern", err);
    ASSERT_EQ(-1, hl_fs_grant_parse("a/**/b", 6, &a, &g, &err));       ASSERT_STREQ("unsupported_pattern", err);
    ASSERT_EQ(-1, hl_fs_grant_parse("data/*/", 7, &a, &g, &err));      ASSERT_STREQ("unsupported_pattern", err); /* trailing-slash pattern */

    ASSERT_EQ((size_t)0, hl_alloc_used(&a));   /* every parsed grant freed */
}

/* ── EXACT: file allowed, sibling denied ─────────────────────────────────────── */
UTEST(fs_policy, exact_allows_file_denies_sibling)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "data.bin" };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));
    ASSERT_EQ((size_t)1, p.read_n);
    ASSERT_EQ((int)HL_FS_ENTRY_EXACT, (int)p.read[0].kind);

    char sc[256];
    HlFsSelection s = hl_fs_policy_select(&p, "data.bin", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_STREQ("data.bin", s.residual);  /* residual under parent anchor */

    s = hl_fs_policy_select(&p, "sibling.bin", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry == NULL); ASSERT_STREQ("permission", s.err);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── SUBTREE: descendants; component-aware ("data" != "database") ────────────── */
UTEST(fs_policy, subtree_descendants_component_aware)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "data" };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));
    ASSERT_EQ((int)HL_FS_ENTRY_SUBTREE, (int)p.read[0].kind);

    char sc[256];
    HlFsSelection s = hl_fs_policy_select(&p, "data/sub/a.csv", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_STREQ("sub/a.csv", s.residual);
    s = hl_fs_policy_select(&p, "data", HL_FS_OPEN_READ, sc, sizeof(sc));   /* grant root */
    ASSERT_TRUE(s.entry != NULL); ASSERT_STREQ(".", s.residual);
    s = hl_fs_policy_select(&p, "database/x", HL_FS_OPEN_READ, sc, sizeof(sc)); /* NOT under data */
    ASSERT_TRUE(s.entry == NULL); ASSERT_STREQ("permission", s.err);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── most-specific: data/ + data/private/ selects the deeper grant ───────────── */
UTEST(fs_policy, most_specific_wins)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "data", "data/private" };
    ASSERT_EQ(0, build_policy(&a, rd, 2, NULL, 0, &p, &err));
    ASSERT_EQ((size_t)2, p.read_n);

    char sc[256];
    /* a path under data/private selects the deeper (2-component) grant: residual is
     * relative to the data/private anchor, so just the leaf. */
    HlFsSelection s = hl_fs_policy_select(&p, "data/private/p.txt", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL);
    ASSERT_EQ((size_t)2, s.entry->grant_n);        /* the data/private entry */
    ASSERT_STREQ("p.txt", s.residual);
    /* a path only under data selects data (residual keeps the deeper components) */
    s = hl_fs_policy_select(&p, "data/a.csv", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_EQ((size_t)1, s.entry->grant_n); ASSERT_STREQ("a.csv", s.residual);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── CREATE (write): out/result.bin, out absent -> anchor at base, deny sibling ─ */
UTEST(fs_policy, create_write_terminal_file)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *wr[] = { "out/result.bin" };       /* out/ absent */
    ASSERT_EQ(0, build_policy(&a, NULL, 0, wr, 1, &p, &err));
    ASSERT_EQ((size_t)1, p.write_n);
    ASSERT_EQ((int)HL_FS_ENTRY_CREATE, (int)p.write[0].kind);
    ASSERT_EQ((size_t)0, p.write[0].anchor_depth);  /* nearest existing ancestor = base */

    char sc[256];
    HlFsSelection s = hl_fs_policy_select(&p, "out/result.bin", HL_FS_OPEN_WRITE, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_STREQ("out/result.bin", s.residual);
    s = hl_fs_policy_select(&p, "out/other.bin", HL_FS_OPEN_WRITE, sc, sizeof(sc));
    ASSERT_TRUE(s.entry == NULL); ASSERT_STREQ("permission", s.err);
    /* write grant is NOT selectable for read (independent sets) */
    s = hl_fs_policy_select(&p, "out/result.bin", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry == NULL); ASSERT_STREQ("permission", s.err);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── empty policy denies everything (fails closed) ───────────────────────────── */
UTEST(fs_policy, empty_policy_denies_all)
{
    setup();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    ASSERT_EQ(0, build_policy(&a, NULL, 0, NULL, 0, &p, &err));
    char sc[256];
    HlFsSelection s = hl_fs_policy_select(&p, "anything", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry == NULL); ASSERT_STREQ("permission", s.err);
    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── PATTERN acceptance matrix (data + *.csv) ────────────────────────────────── */
UTEST(fs_policy, pattern_acceptance_matrix)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "data/*.csv" };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));
    ASSERT_EQ((int)HL_FS_ENTRY_PATTERN, (int)p.read[0].kind);

    char sc[256];
    #define SEL(path) hl_fs_policy_select(&p, path, HL_FS_OPEN_READ, sc, sizeof(sc))
    ASSERT_TRUE(SEL("data/a.csv").entry != NULL);          /* allowed */
    ASSERT_STREQ("a.csv", SEL("data/a.csv").residual);      /* residual = literal caller name */
    ASSERT_TRUE(SEL("data/.csv").entry != NULL);           /* '*' matches zero bytes */
    ASSERT_TRUE(SEL("data/a.txt").entry == NULL);          /* denied: extension mismatch */
    ASSERT_TRUE(SEL("data/sub/a.csv").entry == NULL);      /* denied: '*' never crosses '/' */
    ASSERT_TRUE(SEL("data/a.csv/x").entry == NULL);        /* denied: pattern is terminal */
    /* a symlink NAME matching the pattern still SELECTS at this pure layer; the
     * symlink REFUSAL is enforced when the resolver opens the residual O_NOFOLLOW. */
    ASSERT_TRUE(SEL("data/link.csv").entry != NULL);
    ASSERT_STREQ("link.csv", SEL("data/link.csv").residual);
    #undef SEL

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── shadowing: narrower PATTERN outranks the broader SUBTREE ─────────────────── */
UTEST(fs_policy, pattern_shadows_subtree)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "data", "data/*.csv" };
    ASSERT_EQ(0, build_policy(&a, rd, 2, NULL, 0, &p, &err));
    ASSERT_EQ((size_t)2, p.read_n);

    char sc[256];
    /* data/a.csv matches both; the PATTERN entry (more literal bytes) shadows the
     * SUBTREE - most-specific-wins, not union. */
    HlFsSelection s = hl_fs_policy_select(&p, "data/a.csv", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_EQ((int)HL_FS_ENTRY_PATTERN, (int)s.entry->kind);
    /* data/a.txt matches only the SUBTREE -> allowed via SUBTREE */
    s = hl_fs_policy_select(&p, "data/a.txt", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_EQ((int)HL_FS_ENTRY_SUBTREE, (int)s.entry->kind);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── multi-component PATTERN selection (existing + missing intermediate) ──────── */
UTEST(fs_policy, multi_component_pattern)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "logs/*/*.txt" };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));
    ASSERT_EQ((int)HL_FS_ENTRY_PATTERN, (int)p.read[0].kind);
    ASSERT_EQ((size_t)1, p.read[0].first_pattern);   /* "logs" literal, then two patterns */
    ASSERT_EQ((size_t)1, p.read[0].anchor_depth);    /* logs/ exists */

    char sc[256];
    HlFsSelection s = hl_fs_policy_select(&p, "logs/2026/a.txt", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_STREQ("2026/a.txt", s.residual);  /* literal residual */
    s = hl_fs_policy_select(&p, "logs/2026/a.csv", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry == NULL);                    /* .csv != *.txt */

    /* missing intermediate: write grant whose whole pattern-prefix dir is absent */
    HlFsPolicy p2 = HL_FS_POLICY_INIT;
    const char *wr[] = { "arch/*/*.txt" };            /* arch/ absent */
    ASSERT_EQ(0, build_policy(&a, NULL, 0, wr, 1, &p2, &err));
    ASSERT_EQ((int)HL_FS_ENTRY_PATTERN, (int)p2.write[0].kind);
    ASSERT_EQ((size_t)0, p2.write[0].anchor_depth);  /* anchor falls back to base */
    s = hl_fs_policy_select(&p2, "arch/x/y.txt", HL_FS_OPEN_WRITE, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_STREQ("arch/x/y.txt", s.residual);
    hl_fs_policy_free(&p2);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── dedup + conflict rejection ──────────────────────────────────────────────── */
UTEST(fs_policy, dedup_and_conflict)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;

    /* identical grants deduplicate to one entry */
    const char *rd[] = { "data", "data" };
    ASSERT_EQ(0, build_policy(&a, rd, 2, NULL, 0, &p, &err));
    ASSERT_EQ((size_t)1, p.read_n);
    hl_fs_policy_free(&p);

    /* same components, conflicting terminal intent (file vs dir) -> rejected */
    const char *rd2[] = { "conf", "conf/" };
    ASSERT_EQ(-1, build_policy(&a, rd2, 2, NULL, 0, &p, &err));
    ASSERT_STREQ("conflicting_grant", err);

    ASSERT_EQ((size_t)0, hl_alloc_used(&a));   /* failed compile leaks nothing */
    teardown();
}

/* ── compile-time symlink refusal (EXACT/PATTERN literal prefix is a symlink) ─── */
UTEST(fs_policy, compile_refuses_symlink_prefix)
{
    setup(); build_tree();      /* linkdir -> data (a symlink) */
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;

    const char *rd[] = { "linkdir/x.bin" };            /* EXACT/CREATE via a symlink prefix */
    ASSERT_EQ(-1, build_policy(&a, rd, 1, NULL, 0, &p, &err));
    ASSERT_STREQ("symlink_denied", err);

    const char *rd2[] = { "linkdir/*.csv" };           /* PATTERN via a symlink prefix */
    ASSERT_EQ(-1, build_policy(&a, rd2, 1, NULL, 0, &p, &err));
    ASSERT_STREQ("symlink_denied", err);

    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── invalid mode / scratch too small / INIT + idempotent free ───────────────── */
UTEST(fs_policy, error_paths_and_free_idempotent)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "data" };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));

    char sc[256];
    HlFsSelection s = hl_fs_policy_select(&p, "data/x", (HlFsOpenMode)999, sc, sizeof(sc));
    ASSERT_TRUE(s.entry == NULL); ASSERT_STREQ("permission", s.err);           /* invalid mode */
    char tiny[2];
    s = hl_fs_policy_select(&p, "data/averylongname", HL_FS_OPEN_READ, tiny, sizeof(tiny));
    ASSERT_TRUE(s.entry == NULL); ASSERT_STREQ("invalid_args", s.err);         /* scratch too small */
    s = hl_fs_policy_select(&p, "../escape", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry == NULL); ASSERT_STREQ("invalid_path", s.err);         /* lexical */

    hl_fs_policy_free(&p);
    hl_fs_policy_free(&p);                    /* idempotent double free */
    HlFsPolicy z = HL_FS_POLICY_INIT;
    hl_fs_policy_free(&z);                     /* free on INIT is safe */
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── SUBTREE via a symlinked directory grant is FOLLOWED (contained), not refused ─
 * The ratified design (sec. 6): a SUBTREE follows in-root symlinks. `linkdir` is a
 * symlink to the real `data` dir, so the grant loads and anchors at the target. */
UTEST(fs_policy, subtree_via_symlink_dir)
{
    setup(); build_tree();      /* linkdir -> data (a real dir) */
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "linkdir" };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));
    ASSERT_EQ((size_t)1, p.read_n);
    ASSERT_EQ((int)HL_FS_ENTRY_SUBTREE, (int)p.read[0].kind);   /* followed to a dir */

    char sc[256];
    HlFsSelection s = hl_fs_policy_select(&p, "linkdir/a.csv", HL_FS_OPEN_READ, sc, sizeof(sc));
    ASSERT_TRUE(s.entry != NULL); ASSERT_STREQ("a.csv", s.residual);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── every RETAINED policy fd is close-on-exec (base + all anchors) ──────────── */
UTEST(fs_policy, retained_fds_cloexec)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    /* "data.bin" is a root-level EXACT -> its anchor IS the dup'd base fd (the
     * F_DUPFD_CLOEXEC path); include SUBTREE / PATTERN / CREATE too. */
    const char *rd[] = { "data.bin", "data", "data/*.csv" };
    const char *wr[] = { "out/result.bin" };
    ASSERT_EQ(0, build_policy(&a, rd, 3, wr, 1, &p, &err));

    ASSERT_TRUE((fcntl(p.base_fd, F_GETFD) & FD_CLOEXEC) != 0);
    for (size_t i = 0; i < p.read_n; i++)
        ASSERT_TRUE((fcntl(p.read[i].anchor_fd, F_GETFD) & FD_CLOEXEC) != 0);
    for (size_t i = 0; i < p.write_n; i++)
        ASSERT_TRUE((fcntl(p.write[i].anchor_fd, F_GETFD) & FD_CLOEXEC) != 0);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── allocation-failure injection: every capped-alloc failure leaks nothing ──── */
UTEST(fs_policy, alloc_failure_no_leak)
{
    setup(); build_tree();
    const char *rd[] = { "x/y/z/w.bin" };   /* CREATE: 4 components deep-copied */
    const char *err = NULL;

    /* full footprint (uncapped) */
    HlAllocator a0; hl_alloc_init(&a0, 0);
    HlFsPolicy p0 = HL_FS_POLICY_INIT;
    ASSERT_EQ(0, build_policy(&a0, rd, 1, NULL, 0, &p0, &err));
    size_t peak = hl_alloc_peak(&a0);
    hl_fs_policy_free(&p0);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a0));

    /* Sweep every cap below the footprint: alloc fails at each position in turn
     * (entries array, grant array, and every component string). Each MUST either
     * succeed and free cleanly or fail with zero bytes retained. */
    for (size_t lim = 1; lim <= peak + 16; lim++) {
        HlAllocator a; hl_alloc_init(&a, lim);
        HlFsPolicy p = HL_FS_POLICY_INIT;
        int rc = build_policy(&a, rd, 1, NULL, 0, &p, &err);
        if (rc == 0) hl_fs_policy_free(&p);
        ASSERT_EQ_MSG((size_t)0, hl_alloc_used(&a), "capped-alloc failure leaked bytes");
    }
    teardown();
}

/* ── Sealed copies (policy_seal.h) ───────────────────────────────────────────
 *
 * The cap layer reads the compiled policy and the cap configs on every call, so
 * they live in sealed memory: a heap write must not widen a grant or re-count
 * an allowlist. */

/* Run `poke` in a child; 1 if it died of a memory fault (the page is read-only). */
static int faults(void (*poke)(void *), void *arg)
{
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGSEGV, SIG_DFL);   /* not a sanitizer's handler */
        signal(SIGBUS,  SIG_DFL);
        poke(arg);
        _exit(0);
    }
    if (pid < 0) return 0;
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return 0;
    return WIFSIGNALED(status) &&
           (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS);
}

static void poke_entry(void *arg)
{
    ((volatile HlFsAuthEntry *)arg)->grant_n = 99;
}

UTEST(fs_policy, a_sealed_copy_decides_the_same_and_is_read_only)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "data.bin", "data/*.csv", "logs" };
    const char *wr[] = { "data/sub" };
    ASSERT_EQ(0, build_policy(&a, rd, 3, wr, 1, &p, &err));

    ShSealArena arena;
    ASSERT_EQ(0, sh_seal_arena_init(&arena, hl_fs_policy_sealed_size(&p), "t"));
    const HlFsPolicy *q = hl_fs_policy_copy_sealed(&p, &arena);
    ASSERT_TRUE(q != NULL);
    ASSERT_EQ(0, sh_seal_arena_seal(&arena));
    ASSERT_TRUE(q->read != p.read);

    static const char *paths[] = {
        "data.bin", "sibling.bin", "data/a.csv", "data/a.txt",
        "data/sub/a.csv", "logs/2026/a.txt", "secret.txt", "data/sub/new.txt",
    };
    static const int modes[] = { HL_FS_OPEN_READ, HL_FS_OPEN_WRITE };
    for (size_t m = 0; m < sizeof modes / sizeof modes[0]; m++) {
        for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
            char s1[256], s2[256];
            HlFsSelection x = hl_fs_policy_select(&p, paths[i], modes[m], s1, sizeof s1);
            HlFsSelection y = hl_fs_policy_select(q, paths[i], modes[m], s2, sizeof s2);
            EXPECT_EQ(x.entry == NULL, y.entry == NULL);
            if (x.entry && y.entry) EXPECT_STREQ(x.residual, y.residual);
            if (!x.entry && !y.entry) EXPECT_STREQ(x.err, y.err);
        }
    }

    EXPECT_TRUE(faults(poke_entry, (void *)(uintptr_t)&q->read[0]));

    sh_seal_arena_destroy(&arena);
    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

static void poke_env_count(void *arg)
{
    ((volatile HlEnvConfig *)arg)->count = 32;
}

UTEST(fs_policy, the_runtime_s_cap_configs_move_into_sealed_memory)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "data.bin" };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));

    static const char *envs[] = { "HOME", "PATH" };
    HlEnvConfig env = { envs, 2 };
    HlFsConfig  fs  = { base, strlen(base), &p };
    HlRuntime rt;
    memset(&rt, 0, sizeof rt);
    rt.env_cfg = &env;
    rt.fs_cfg  = &fs;

    ShSealArena arena;
    ASSERT_EQ(0, hl_policy_seal_cap_configs(&rt, &arena));
    ASSERT_TRUE(rt.env_cfg != &env);
    /* Copied at their types' alignment: memdup (alignment 1) after the
     * base_dir strdup left the HlEnvConfig on an odd address (UBSan). */
    ASSERT_EQ(0u, (unsigned)((uintptr_t)rt.env_cfg % _Alignof(HlEnvConfig)));
    ASSERT_EQ(0u, (unsigned)((uintptr_t)rt.fs_cfg % _Alignof(HlFsConfig)));
    ASSERT_EQ(2, rt.env_cfg->count);
    ASSERT_TRUE(rt.env_cfg->allowed == envs);
    ASSERT_TRUE(rt.fs_cfg != &fs);
    ASSERT_TRUE(rt.fs_cfg->base_dir != base);
    ASSERT_STREQ(base, rt.fs_cfg->base_dir);
    ASSERT_TRUE(rt.fs_cfg->policy != &p);

    char sc[256];
    HlFsSelection sel = hl_fs_policy_select(rt.fs_cfg->policy, "data.bin",
                                            HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(sel.entry != NULL);
    EXPECT_TRUE(faults(poke_env_count, rt.env_cfg));

    sh_seal_arena_destroy(&arena);
    hl_fs_policy_free(&p);
    teardown();
}

/* ── Policy spans: the ROOT pointers are sealed too ───────────────────────── */

static void poke_rt_http_cfg(void *arg)
{
    ((volatile HlRuntime *)arg)->http_cfg = (HlHttpConfig *)(uintptr_t)1;
}

static void poke_rt_mutable(void *arg)
{
    ((volatile HlRuntime *)arg)->import_tracker_count = 5;   /* outside the span */
    _exit(0);
}

UTEST(policy_span, a_sealed_runtime_cannot_be_repointed)
{
    /* What a factory does: page-aligned, owned. */
    HlRuntime *rt = hl_policy_page_alloc(sizeof *rt);
    ASSERT_TRUE(rt != NULL);
    rt->policy_page_owned = 1;
    static HlEnvConfig env;
    rt->env_cfg = &env;
    ASSERT_EQ(0, hl_policy_seal_runtime(rt));

    EXPECT_TRUE(rt->env_cfg == &env);                 /* still readable */
    EXPECT_TRUE(faults(poke_rt_http_cfg, rt));        /* the span is RO */
    EXPECT_FALSE(faults(poke_rt_mutable, rt));        /* the rest is not */

    ASSERT_EQ(0, hl_policy_unseal_runtime(rt));
    rt->http_cfg = NULL;                              /* writable again */
    hl_policy_page_free(rt, sizeof *rt);
}

UTEST(policy_span, a_runtime_not_from_a_factory_refuses_to_seal)
{
    /* Not page-aligned / not owned: sealing would protect the wrong bytes. */
    static HlRuntime rt;
    EXPECT_EQ(-1, hl_policy_seal_runtime(&rt));
}

#ifdef HL_ENABLE_DB
static void poke_registry(void *arg)
{
    /* The first word of the registry is its manifest pointer (in the span). */
    *(volatile uintptr_t *)arg = 1;
}

UTEST(policy_span, a_sealed_registry_keeps_its_dsn_sources)
{
    static HlManifest m;
    HlDbRegistry *reg = hl_db_registry_create(NULL, ":memory:", NULL);
    ASSERT_TRUE(reg != NULL);
    hl_db_registry_set_manifest(reg, &m);
    ASSERT_EQ(0, hl_db_registry_seal(reg));

    /* After the seal the manifest can no longer be swapped... */
    static HlManifest other;
    hl_db_registry_set_manifest(reg, &other);
    EXPECT_TRUE(hl_db_registry_dynamic_policy(reg) == &m.databases.dynamic);
    /* ...nor written behind the API. */
    EXPECT_TRUE(faults(poke_registry, reg));

    /* The -d DSN still resolves, and a worker's DSN is worked out from the
     * sealed sources rather than a stored copy. */
    const char *err = NULL;
    HlDbHandle *h = hl_db_registry_get(reg, "default", &err);
    ASSERT_TRUE(h != NULL);
    EXPECT_STREQ(":memory:", hl_db_registry_dsn_for(reg, h));

    hl_db_registry_destroy(reg);
}

UTEST(policy_span, an_overlong_default_dsn_is_refused)
{
    static char dsn[9000];
    memset(dsn, 'a', sizeof dsn - 1);
    EXPECT_TRUE(hl_db_registry_create(NULL, dsn, NULL) == NULL);
}
#endif

/* ── audit 37: <app>/.hull is never reachable by app capabilities ──────────────
 * It holds the `hull dev --agent` sidecars an agent trusts as Hull's output. */
UTEST(fs_policy, hull_dir_grant_is_refused)
{
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsGrant g = HL_FS_GRANT_INIT; const char *err = NULL;
    const char *bad[] = { ".hull", ".hull/", ".hull/dev.json", "./.hull/x", ".HULL/",
                          ".Hull/last_error.json" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        err = NULL;
        EXPECT_EQ(-1, hl_fs_grant_parse(bad[i], strlen(bad[i]), &a, &g, &err));
        EXPECT_STREQ("reserved_path", err);
    }
    /* only the app root's .hull: a nested one, or a longer name, is the app's */
    ASSERT_EQ(0, hl_fs_grant_parse("data/.hull/x", 12, &a, &g, &err)); hl_fs_grant_free(&g);
    ASSERT_EQ(0, hl_fs_grant_parse(".hullx", 6, &a, &g, &err));        hl_fs_grant_free(&g);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
}

/* ── the @state/ root (shared/state_dir.h, platform gap 3) ───────────────────── */
UTEST(fs_policy, state_grant_parses_and_other_at_roots_are_reserved)
{
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsGrant g = HL_FS_GRANT_INIT; const char *err = NULL;
    ASSERT_EQ(0, hl_fs_grant_parse("@state/keys/", 12, &a, &g, &err));
    EXPECT_EQ(1, g.state); EXPECT_EQ((size_t)1, g.n); EXPECT_STREQ("keys", g.comp[0]);
    EXPECT_EQ(1, g.directory_intent);
    hl_fs_grant_free(&g);
    ASSERT_EQ(0, hl_fs_grant_parse("@state/", 7, &a, &g, &err));      /* the state root itself */
    EXPECT_EQ(1, g.state); EXPECT_EQ((size_t)0, g.n);
    hl_fs_grant_free(&g);
    ASSERT_EQ(0, hl_fs_grant_parse("@state", 6, &a, &g, &err));
    EXPECT_EQ(1, g.state); EXPECT_EQ((size_t)0, g.n);
    hl_fs_grant_free(&g);
    const char *bad[] = { "@other/x", "@", "@State/x", "@state/@state/x", "@statex/y",
                          "@state/.hull/x" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        err = NULL;
        EXPECT_EQ(-1, hl_fs_grant_parse(bad[i], strlen(bad[i]), &a, &g, &err));
        EXPECT_STREQ("reserved_path", err);
    }
    /* '@' is reserved only as the FIRST component */
    ASSERT_EQ(0, hl_fs_grant_parse("data/@x", 7, &a, &g, &err)); EXPECT_EQ(0, g.state); hl_fs_grant_free(&g);
    EXPECT_EQ(1, hl_fs_grant_is_state("@state/keys"));
    EXPECT_EQ(1, hl_fs_grant_is_state("@state"));
    EXPECT_EQ(0, hl_fs_grant_is_state("@statex"));
    EXPECT_EQ(0, hl_fs_grant_is_state("keys/@state"));
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
}

UTEST(fs_policy, state_name_is_a_plain_directory_name)
{
    const char *ok[] = { "hsctl", "a", "my-tool.v2", "x_y", "0abc" };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
        EXPECT_EQ(1, hl_state_dir_name_valid(ok[i]));
    const char *bad[] = { "", ".", "..", "a..b", "-x", "_x", ".x", "Hsctl", "a/b", "a b",
                          "a\\b", NULL };
    for (size_t i = 0; bad[i]; i++)
        EXPECT_EQ(0, hl_state_dir_name_valid(bad[i]));
    EXPECT_EQ(0, hl_state_dir_name_valid(NULL));
    char longname[66];
    memset(longname, 'a', 65); longname[65] = '\0';
    EXPECT_EQ(0, hl_state_dir_name_valid(longname));   /* 65 > 64 */
    longname[64] = '\0';
    EXPECT_EQ(1, hl_state_dir_name_valid(longname));
}

UTEST(fs_policy, state_grant_without_a_state_dir_fails_to_compile)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *wr[] = { "@state/keys/" };
    ASSERT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, NULL, 0, wr, 1, &p, &err));
    EXPECT_STREQ("state_dir_missing", err);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

UTEST(fs_policy, state_root_is_a_second_namespace)
{
    setup(); build_tree();
    char state[300];
    snprintf(state, sizeof state, "%s_state", base);
    mkdir(state, 0700);
    { char p[512]; snprintf(p, sizeof p, "%s/keys", state); mkdir(p, 0700);
      snprintf(p, sizeof p, "%s/keys/trust.key", state);
      FILE *f = fopen(p, "wb"); if (f) { fputs("k", f); fclose(f); }
      snprintf(p, sizeof p, "%s/.hull", state); mkdir(p, 0700); }
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "@state/", "data" };
    const char *wr[] = { "@state/keys/", "@state/notes.txt" };
    ASSERT_EQ(0, hl_fs_policy_compile_manifest_ex(base, state, &a, rd, 2, wr, 2, &p, &err));
    ASSERT_TRUE(p.state_fd >= 0);
    ASSERT_EQ((size_t)2, p.read_n); ASSERT_EQ((size_t)2, p.write_n);

    char sc[256];
    /* a state path selects a state entry, anchored under the state dir */
    HlFsSelection s = hl_fs_policy_select(&p, "@state/keys/trust.key", HL_FS_OPEN_WRITE, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_EQ(1, s.entry->state); EXPECT_STREQ("trust.key", s.residual);
    s = hl_fs_policy_select(&p, "@state/keys/trust.key", HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_EQ(1, s.entry->state);
    s = hl_fs_policy_select(&p, "@state/notes.txt", HL_FS_OPEN_WRITE, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_EQ((int)HL_FS_ENTRY_CREATE, (int)s.entry->kind);
    /* the SAME relative path under the app root is another namespace: no grant */
    s = hl_fs_policy_select(&p, "keys/trust.key", HL_FS_OPEN_WRITE, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("permission", s.err);
    /* and an app grant does not reach into the state root */
    s = hl_fs_policy_select(&p, "@state/data/a.csv", HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(s.entry != NULL); EXPECT_EQ(1, s.entry->state);   /* the "@state/" read root governs */
    s = hl_fs_policy_select(&p, "data/a.csv", HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_EQ(0, s.entry->state);
    /* reserved and lexical refusals hold on the state side too */
    s = hl_fs_policy_select(&p, "@state/.hull/x", HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("reserved_path", s.err);
    s = hl_fs_policy_select(&p, "@state/../x", HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("invalid_path", s.err);
    s = hl_fs_policy_select(&p, "@other/x", HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("reserved_path", s.err);
    /* the state root lists and stats */
    HlFsListSelection l = hl_fs_policy_select_list(&p, "@state", sc, sizeof sc);
    ASSERT_TRUE(l.entry != NULL); EXPECT_EQ(1, l.entry->state); EXPECT_STREQ(".", l.residual);
    s = hl_fs_policy_select_stat(&p, "@state/keys", sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_EQ(1, s.entry->state);

    hl_fs_policy_free(&p);
    EXPECT_EQ(-1, p.state_fd);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    { char cmd[700]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", state); (void)system(cmd); }
    teardown();
}

/* ── absolute read grants (HL_FS_ROOT_ABSOLUTE) ─────────────────────────────── */

/* A directory outside the app root (a sibling of it, not inside), with
 * files and a symbolic link out of it. */
static char ext[300];
static void ext_setup(void)
{
    snprintf(ext, sizeof ext, "%s_ext", base);
    mkdir(ext, 0755);
    char p[512];
    const char *files[] = { "a.json", "b.txt", "sub/c.json" };
    snprintf(p, sizeof p, "%s/sub", ext); mkdir(p, 0755);
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", ext, files[i]);
        FILE *f = fopen(p, "wb"); if (f) { fputs("x", f); fclose(f); }
    }
    snprintf(p, sizeof p, "%s/out", ext);
    char t[512]; snprintf(t, sizeof t, "%s/secret.txt", base);
    unlink(p); symlink(t, p);                          /* a link out of the grant */
    snprintf(p, sizeof p, "%s/sub/esc", ext);          /* one INSIDE the granted dir */
    unlink(p); symlink(t, p);
    snprintf(p, sizeof p, "%s/sub/up", ext);
    unlink(p); symlink("../b.txt", p);                 /* relative, climbing out */
}
static void ext_teardown(void)
{ char cmd[700]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", ext); (void)system(cmd); }

static int read_selected(const HlFsSelection *s)
{
    const char *e = NULL;
    int fd = hl_fs_open_at(s->entry->anchor_fd, s->residual, HL_FS_OPEN_READ, 0, &e);
    if (fd >= 0) close(fd);
    return fd >= 0;
}

UTEST(fs_policy, absolute_read_grants_select_and_confine)
{
    setup(); build_tree(); ext_setup();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    char g_dir[400], g_file[400], g_pat[400];
    snprintf(g_dir, sizeof g_dir, "%s/sub/", ext);
    snprintf(g_file, sizeof g_file, "%s/a.json", ext);
    snprintf(g_pat, sizeof g_pat, "%s/*.txt", ext);
    const char *rd[] = { g_dir, g_file, g_pat, "data" };
    ASSERT_EQ(0, hl_fs_policy_compile_manifest(base, &a, rd, 4, NULL, 0, &p, &err));

    char sc[512], cp[512];
    /* the directory grant: a file under it */
    snprintf(cp, sizeof cp, "%s/sub/c.json", ext);
    HlFsSelection s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_EQ(HL_FS_ROOT_ABSOLUTE, s.entry->state);
    EXPECT_STREQ("c.json", s.residual); EXPECT_TRUE(read_selected(&s));
    /* the exact file, and the pattern */
    s = hl_fs_policy_select(&p, g_file, HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_TRUE(read_selected(&s));
    snprintf(cp, sizeof cp, "%s/b.txt", ext);
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_TRUE(read_selected(&s));
    /* a sibling no grant names, and the link out of the grant's directory */
    snprintf(cp, sizeof cp, "%s/b.json", ext);
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("permission", s.err);
    snprintf(cp, sizeof cp, "%s/out", ext);
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL);
    /* a link inside the granted directory cannot lead out of it: the entry
     * selects it, the resolver (rooted at the grant) refuses or contains it */
    snprintf(cp, sizeof cp, "%s/sub/esc", ext);
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_FALSE(read_selected(&s));
    snprintf(cp, sizeof cp, "%s/sub/up", ext);
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_FALSE(read_selected(&s));
    /* ".." never climbs out */
    snprintf(cp, sizeof cp, "%s/sub/../b.json", ext);
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("invalid_path", s.err);
    /* never written, and the two namespaces stay apart */
    snprintf(cp, sizeof cp, "%s/sub/c.json", ext);
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_WRITE, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL);
    s = hl_fs_policy_select(&p, "data/a.csv", HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_EQ(HL_FS_ROOT_APP, s.entry->state);
    snprintf(cp, sizeof cp, "%s/data/a.csv", base);              /* the app root, absolutely */
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("permission", s.err);
    /* lists */
    snprintf(cp, sizeof cp, "%s/sub", ext);
    HlFsListSelection l = hl_fs_policy_select_list(&p, cp, sc, sizeof sc);
    ASSERT_TRUE(l.entry != NULL); EXPECT_STREQ(".", l.residual);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    ext_teardown(); teardown();
}

UTEST(fs_policy, absolute_grant_through_a_linked_prefix)
{
    setup(); build_tree(); ext_setup();
    char link[400]; snprintf(link, sizeof link, "%s_lnk", base);
    unlink(link); ASSERT_EQ(0, symlink(ext, link));            /* as /etc -> /private/etc */
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    char g_file[400]; snprintf(g_file, sizeof g_file, "%s/a.json", link);
    char g_dir[400];  snprintf(g_dir, sizeof g_dir, "%s/sub/", link);
    const char *rd[] = { g_file, g_dir };
    ASSERT_EQ(0, hl_fs_policy_compile_manifest(base, &a, rd, 2, NULL, 0, &p, &err));
    char sc[512], cp[512];
    HlFsSelection s = hl_fs_policy_select(&p, g_file, HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_STREQ("a.json", s.residual); EXPECT_TRUE(read_selected(&s));
    snprintf(cp, sizeof cp, "%s/sub/c.json", link);
    s = hl_fs_policy_select(&p, cp, HL_FS_OPEN_READ, sc, sizeof sc);
    ASSERT_TRUE(s.entry != NULL); EXPECT_TRUE(read_selected(&s));
    /* a leaf that is itself a link is refused, as for any exact grant */
    char g_out[400]; snprintf(g_out, sizeof g_out, "%s/out", ext);
    const char *rd2[] = { g_out };
    HlFsPolicy q = HL_FS_POLICY_INIT;
    EXPECT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, rd2, 1, NULL, 0, &q, &err));
    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    unlink(link); ext_teardown(); teardown();
}

UTEST(fs_policy, absolute_grants_refused_at_compile)
{
    setup(); build_tree(); ext_setup();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    char g[400];
    /* the app root itself, an ancestor of it, a path inside it */
    snprintf(g, sizeof g, "%s/", base);
    const char *r1[] = { g };
    EXPECT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, r1, 1, NULL, 0, &p, &err));
    EXPECT_STREQ("overlaps_app_root", err);
    char parent[400]; snprintf(parent, sizeof parent, "%s", base);
    char *sl = strrchr(parent, '/'); ASSERT_TRUE(sl != NULL); sl[1] = '\0';
    const char *r2[] = { parent };
    EXPECT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, r2, 1, NULL, 0, &p, &err));
    snprintf(g, sizeof g, "%s/data/a.csv", base);
    const char *r3[] = { g };
    EXPECT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, r3, 1, NULL, 0, &p, &err));
    EXPECT_STREQ("overlaps_app_root", err);
    /* a root that does not exist */
    snprintf(g, sizeof g, "%s/nope/x.json", ext);
    const char *r4[] = { g };
    EXPECT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, r4, 1, NULL, 0, &p, &err));
    EXPECT_STREQ("not_found", err);
    /* the home directory */
    const char *home = getenv("HOME");
    if (home && home[0] == '/') {
        snprintf(g, sizeof g, "%s/", home);
        const char *r5[] = { g };
        EXPECT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, r5, 1, NULL, 0, &p, &err));
        EXPECT_STREQ("too_broad", err);
    }
    /* fs.write */
    snprintf(g, sizeof g, "%s/sub/", ext);
    const char *w1[] = { g };
    EXPECT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, NULL, 0, w1, 1, &p, &err));
    EXPECT_STREQ("absolute_write", err);
    /* Windows */
    hl_host_test_force_windows(1);
    const char *r6[] = { g };
    EXPECT_EQ(-1, hl_fs_policy_compile_manifest(base, &a, r6, 1, NULL, 0, &p, &err));
    EXPECT_STREQ("unsupported_on_host", err);
    hl_host_test_force_windows(0);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    ext_teardown(); teardown();
}

UTEST(fs_policy, absolute_kernel_path)
{
    setup(); ext_setup();
    /* realpath's buffer is PATH_MAX: glibc's _FORTIFY_SOURCE aborts on less. */
    char out[PATH_MAX], g[400], real[PATH_MAX];
    EXPECT_EQ(0, hl_fs_grant_abs_kernel_path("data/x", out, sizeof out));
    ASSERT_TRUE(realpath(ext, real) != NULL);
    snprintf(g, sizeof g, "%s/sub/", ext);
    ASSERT_EQ(1, hl_fs_grant_abs_kernel_path(g, out, sizeof out));
    char want[PATH_MAX + 32]; snprintf(want, sizeof want, "%s/sub", real); EXPECT_STREQ(want, out);
    snprintf(g, sizeof g, "%s/*.txt", ext);
    ASSERT_EQ(1, hl_fs_grant_abs_kernel_path(g, out, sizeof out)); EXPECT_STREQ(real, out);
    snprintf(g, sizeof g, "%s/a.json", ext);
    ASSERT_EQ(1, hl_fs_grant_abs_kernel_path(g, out, sizeof out));
    snprintf(want, sizeof want, "%s/a.json", real); EXPECT_STREQ(want, out);
    snprintf(g, sizeof g, "%s/missing.json", ext);                /* not there yet: its dir */
    ASSERT_EQ(1, hl_fs_grant_abs_kernel_path(g, out, sizeof out)); EXPECT_STREQ(real, out);
    ext_teardown(); teardown();
}

UTEST(fs_policy, hull_dir_caller_paths_are_refused)
{
    setup(); build_tree();
    mk_dir(".hull"); mk_file(".hull/dev.json");
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "." };
    const char *wr[] = { "." };
    ASSERT_EQ(0, build_policy(&a, rd, 1, wr, 1, &p, &err));

    char sc[256];
    const char *bad[] = { ".hull/dev.json", "./.hull/dev.json", ".HULL/dev.json",
                          ".hUlL/x", ".hull" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        HlFsSelection s = hl_fs_policy_select(&p, bad[i], HL_FS_OPEN_READ, sc, sizeof sc);
        EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("reserved_path", s.err);
        s = hl_fs_policy_select(&p, bad[i], HL_FS_OPEN_WRITE, sc, sizeof sc);
        EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("reserved_path", s.err);
        s = hl_fs_policy_select_stat(&p, bad[i], sc, sizeof sc);
        EXPECT_TRUE(s.entry == NULL); EXPECT_STREQ("reserved_path", s.err);
        HlFsListSelection l = hl_fs_policy_select_list(&p, bad[i], sc, sizeof sc);
        EXPECT_TRUE(l.entry == NULL); EXPECT_STREQ("reserved_path", l.err);
    }
    /* the rest of the tree is untouched */
    HlFsSelection ok = hl_fs_policy_select(&p, "data/a.csv", HL_FS_OPEN_READ, sc, sizeof sc);
    EXPECT_TRUE(ok.entry != NULL);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

UTEST(fs_policy, hull_dir_unreachable_through_a_symlink)
{
    setup(); build_tree();
    mk_dir(".hull"); mk_file(".hull/dev.json");
    mk_link(".hull", "alias");               /* in-root symlink to the reserved dir */
    mk_link("../.hull/dev.json", "data/leak");
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "." };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));
    int root = p.read[0].anchor_fd;

    const char *e = NULL;
    EXPECT_EQ(-1, hl_fs_open_at(root, "alias/dev.json", HL_FS_OPEN_READ, 0, &e));
    EXPECT_STREQ("reserved_path", e);
    e = NULL;
    EXPECT_EQ(-1, hl_fs_open_at(root, "data/leak", HL_FS_OPEN_READ, 0, &e));
    EXPECT_STREQ("reserved_path", e);
    e = NULL;
    EXPECT_EQ(-1, hl_fs_open_at(root, "alias", HL_FS_OPEN_DIR, 0, &e));
    EXPECT_STREQ("reserved_path", e);
    e = NULL;
    EXPECT_EQ(-1, hl_fs_open_at(root, "alias/new.json", HL_FS_OPEN_WRITE, 0644, &e));
    EXPECT_STREQ("reserved_path", e);
    HlFsParent par;
    e = NULL;
    EXPECT_EQ(-1, hl_fs_resolve_parent(root, "alias/dev.json", HL_FS_SYMLINK_FOLLOW, &par, &e));
    EXPECT_STREQ("reserved_path", e);
    {   /* nothing was created through the alias */
        char np[512]; struct stat st;
        snprintf(np, sizeof np, "%s/.hull/new.json", base);
        EXPECT_NE(0, lstat(np, &st));
    }
    /* a grant that IS such a symlink fails the compile */
    hl_fs_policy_free(&p);
    const char *rd2[] = { "alias" };
    p = HL_FS_POLICY_INIT;
    int rc2 = build_policy(&a, rd2, 1, NULL, 0, &p, &err);
    EXPECT_EQ(-1, rc2);
    EXPECT_STREQ("reserved_path", err);

    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

/* ── audit 44: the Windows path rule is one predicate ─────────────────────── */
/* split_caller now takes the Windows refusals from the shared
 * hl_host_path_unsafe_on_windows (the rule file DSNs use too): forced-Windows,
 * a backslash, a drive, a trailing dot / space and an 8.3 short name are all
 * "invalid_path" under a root grant, and ordinary names still select. */
UTEST(fs_policy_audit44, windows_rule_is_shared)
{
    setup(); build_tree();
    HlAllocator a; hl_alloc_init(&a, 0);
    HlFsPolicy p = HL_FS_POLICY_INIT; const char *err = NULL;
    const char *rd[] = { "." };
    ASSERT_EQ(0, build_policy(&a, rd, 1, NULL, 0, &p, &err));
    hl_host_test_force_windows(1);
    static const char *const bad[] = { "data\\..\\..\\x", "C:x", "data.bin.",
                                       "data.bin ", "DATA~1.BIN", "a/b~2/c" };
    char sc[256];
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        HlFsSelection s = hl_fs_policy_select(&p, bad[i], HL_FS_OPEN_READ, sc, sizeof(sc));
        EXPECT_TRUE(s.entry == NULL);
        EXPECT_TRUE(s.err && strcmp(s.err, "invalid_path") == 0);
        EXPECT_EQ(1, hl_host_path_unsafe_on_windows(bad[i]));
    }
    HlFsSelection s = hl_fs_policy_select(&p, "./data.bin", HL_FS_OPEN_READ, sc, sizeof(sc));
    EXPECT_TRUE(s.entry != NULL);
    EXPECT_EQ(0, hl_host_path_unsafe_on_windows("./data/a..b/c.db"));
    hl_host_test_force_windows(0);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        EXPECT_EQ(0, hl_host_path_unsafe_on_windows(bad[i]));   /* POSIX: name bytes */
    hl_host_test_force_windows(-1);
    hl_fs_policy_free(&p);
    ASSERT_EQ((size_t)0, hl_alloc_used(&a));
    teardown();
}

UTEST_MAIN();
