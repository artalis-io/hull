/*
 * test_cosmocc_identity.c - which cosmocc an app build links with
 * (src/hull/cosmocc_identity.c; hull build warns, never refuses).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/cosmocc_identity.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../test_tmpdir.h"

static char *make_tmpdir(void)
{
    char tmpl[HL_TEST_PATH_MAX];
    char *dir = hl_test_mkdtemp(tmpl, sizeof tmpl, "hull_cosmocc_id");
    return dir ? strdup(dir) : NULL;
}

static int write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(content);
    int ok = fwrite(content, 1, n, f) == n;
    return (fclose(f) == 0 && ok) ? 0 : -1;
}

/* The fixture tree is small and fixed: remove what fx_tree makes. */
static void rm_tree(const char *dir)
{
    static const char *const rel[] = {
        "/cosmocc-link",
        "/tree/x86_64-linux-cosmo/lib/libcosmo.a", "/tree/aarch64-linux-cosmo/lib/libcosmo.a",
        "/tree/bin/cosmocc", "/tree/x86_64-linux-cosmo/lib", "/tree/aarch64-linux-cosmo/lib",
        "/tree/x86_64-linux-cosmo", "/tree/aarch64-linux-cosmo", "/tree/bin", "/tree", "",
    };
    char p[1024];
    for (size_t i = 0; i < sizeof rel / sizeof rel[0]; i++) {
        snprintf(p, sizeof p, "%s%s", dir, rel[i]);
        if (unlink(p) != 0) rmdir(p);
    }
}

/* sha256 of the fixture archives' contents. */
#define FX_X86  "02bc2868f4a65a8d7022990ee4a16edaf29e533dca167706bbfeb23f964f481d" /* "x86-lib" */
#define FX_ARM  "4bec3ef7fc642c2da3b8d54a8a8e8c59493da7793446a81b04524e95bb793a03" /* "arm-lib" */
#define FX_RX86 "95d68571c37757fa42ffc1efd629f7d818b40af85fa1490f5eaaa73db964afb8" /* "ref-x86" */
#define FX_RARM "b0d7151167f55f6d8dae976a2ce689a930aeefd5f1c973080084517ff9dfbb34" /* "ref-arm" */

static const HlCosmoccPolicy fx_policy = {
    "5.1.0", "16.2.0", FX_X86, FX_ARM, "4.0.2", FX_RX86, FX_RARM
};

/* <dir>/tree/bin/cosmocc + both libcosmo.a with the given contents (NULL =
 * leave that archive out). Writes the driver path to `drv`. */
static int fx_tree(const char *dir, const char *x86, const char *arm,
                   char *drv, size_t drvsz)
{
    char p[1024];
    const char *subs[] = { "/tree", "/tree/bin", "/tree/x86_64-linux-cosmo",
                           "/tree/x86_64-linux-cosmo/lib", "/tree/aarch64-linux-cosmo",
                           "/tree/aarch64-linux-cosmo/lib" };
    for (size_t i = 0; i < sizeof subs / sizeof subs[0]; i++) {
        snprintf(p, sizeof p, "%s%s", dir, subs[i]);
        if (mkdir(p, 0755) != 0 && errno != EEXIST) return -1;
    }
    snprintf(drv, drvsz, "%s/tree/bin/cosmocc", dir);
    if (write_file(drv, "#!/bin/sh\n") != 0) return -1;
    snprintf(p, sizeof p, "%s/tree/x86_64-linux-cosmo/lib/libcosmo.a", dir);
    if (x86 && write_file(p, x86) != 0) return -1;
    snprintf(p, sizeof p, "%s/tree/aarch64-linux-cosmo/lib/libcosmo.a", dir);
    if (arm && write_file(p, arm) != 0) return -1;
    return 0;
}

static int fx_refuse(const char *path, void *ud) { (void)path; (void)ud; return -1; }
static int fx_allow(const char *path, void *ud) { (*(int *)ud)++; (void)path; return 0; }

UTEST(cosmocc_identity, qualified_tree_and_gcc)
{
    char *dir = make_tmpdir(); ASSERT_NE((void *)dir, NULL);
    char drv[1024], detail[2048];
    ASSERT_EQ(fx_tree(dir, "x86-lib", "arm-lib", drv, sizeof drv), 0);
    int asked = 0;
    ASSERT_EQ((int)hl_cosmocc_identify(drv, &fx_policy, "cosmocc (GCC) 16.2.0\nCopyright\n",
                                       fx_allow, &asked, detail, sizeof detail),
              (int)HL_COSMOCC_QUALIFIED);
    ASSERT_EQ(asked, 2);
    ASSERT_NE((void *)strstr(detail, "/tree (GCC 16.2.0)"), NULL);
    /* Trailing text after the version, as a dated GCC prints it. */
    ASSERT_EQ((int)hl_cosmocc_identify(drv, &fx_policy, "x (GCC) 16.2.0 20260601\n",
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_QUALIFIED);
    rm_tree(dir); free(dir);
}

UTEST(cosmocc_identity, same_archives_other_gcc_is_unqualified)
{
    char *dir = make_tmpdir(); ASSERT_NE((void *)dir, NULL);
    char drv[1024], detail[2048];
    ASSERT_EQ(fx_tree(dir, "x86-lib", "arm-lib", drv, sizeof drv), 0);
    ASSERT_EQ((int)hl_cosmocc_identify(drv, &fx_policy, "cosmocc (GCC) 16.1.0\n",
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_UNQUALIFIED);
    ASSERT_NE((void *)strstr(detail, "GCC 16.1.0"), NULL);
    /* The version on a later line does not count. */
    ASSERT_EQ((int)hl_cosmocc_identify(drv, &fx_policy, "cosmocc\n(GCC) 16.2.0\n",
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_UNQUALIFIED);
    rm_tree(dir); free(dir);
}

UTEST(cosmocc_identity, reference_and_other_archives)
{
    char *dir = make_tmpdir(); ASSERT_NE((void *)dir, NULL);
    char drv[1024], detail[2048];
    ASSERT_EQ(fx_tree(dir, "ref-x86", "ref-arm", drv, sizeof drv), 0);
    ASSERT_EQ((int)hl_cosmocc_identify(drv, &fx_policy, "cosmocc (GCC) 14.1.0\n",
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_REFERENCE);
    /* One archive differing from the qualified pair. */
    ASSERT_EQ(fx_tree(dir, "x86-lib", "arm-lib-other", drv, sizeof drv), 0);
    ASSERT_EQ((int)hl_cosmocc_identify(drv, &fx_policy, "cosmocc (GCC) 16.2.0\n",
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_UNQUALIFIED);
    ASSERT_NE((void *)strstr(detail, "x86_64 02bc2868f4a6"), NULL);
    rm_tree(dir); free(dir);
}

UTEST(cosmocc_identity, symlinked_driver_finds_its_tree)
{
    char *dir = make_tmpdir(); ASSERT_NE((void *)dir, NULL);
    char drv[1024], link[1024], detail[2048];
    ASSERT_EQ(fx_tree(dir, "x86-lib", "arm-lib", drv, sizeof drv), 0);
    snprintf(link, sizeof link, "%s/cosmocc-link", dir);
    ASSERT_EQ(symlink(drv, link), 0);
    ASSERT_EQ((int)hl_cosmocc_identify(link, &fx_policy, "cosmocc (GCC) 16.2.0\n",
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_QUALIFIED);
    rm_tree(dir); free(dir);
}

UTEST(cosmocc_identity, unreadable_is_unqualified)
{
    char *dir = make_tmpdir(); ASSERT_NE((void *)dir, NULL);
    char drv[1024], detail[2048], missing[1024];
    /* No aarch64 archive. */
    ASSERT_EQ(fx_tree(dir, "x86-lib", NULL, drv, sizeof drv), 0);
    ASSERT_EQ((int)hl_cosmocc_identify(drv, &fx_policy, "cosmocc (GCC) 16.2.0\n",
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_UNQUALIFIED);
    ASSERT_NE((void *)strstr(detail, "no readable libcosmo.a pair"), NULL);
    /* The sandbox allowlist refusing the archives. */
    ASSERT_EQ(fx_tree(dir, "x86-lib", "arm-lib", drv, sizeof drv), 0);
    ASSERT_EQ((int)hl_cosmocc_identify(drv, &fx_policy, "cosmocc (GCC) 16.2.0\n",
                                       fx_refuse, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_UNQUALIFIED);
    ASSERT_NE((void *)strstr(detail, "outside the tool sandbox"), NULL);
    /* A driver that does not exist; a bare name not on PATH. */
    snprintf(missing, sizeof missing, "%s/nope/bin/cosmocc", dir);
    ASSERT_EQ((int)hl_cosmocc_identify(missing, &fx_policy, "cosmocc (GCC) 16.2.0\n",
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_UNQUALIFIED);
    ASSERT_EQ((int)hl_cosmocc_identify("hull-no-such-cosmocc-xyz", &fx_policy, NULL,
                                       NULL, NULL, detail, sizeof detail),
              (int)HL_COSMOCC_UNQUALIFIED);
    ASSERT_EQ((int)hl_cosmocc_identify(NULL, NULL, NULL, NULL, NULL, NULL, 0),
              (int)HL_COSMOCC_UNQUALIFIED);
    rm_tree(dir); free(dir);
}

UTEST(cosmocc_identity, built_in_policy_is_mk_toolchain)
{
    const HlCosmoccPolicy *p = hl_cosmocc_policy();
    /* The values come from mk/toolchain.mk (a generated header); only their
     * shape is checked here, so a toolchain move does not edit this test. */
    ASSERT_TRUE(p->version[0] >= '0' && p->version[0] <= '9');
    ASSERT_TRUE(p->gcc_version[0] >= '0' && p->gcc_version[0] <= '9');
    ASSERT_EQ(strlen(p->x86_64), 64u);
    ASSERT_EQ(strlen(p->aarch64), 64u);
    ASSERT_EQ(strlen(p->ref_x86_64), 64u);
    ASSERT_EQ(strlen(p->ref_aarch64), 64u);
}

UTEST_MAIN()
