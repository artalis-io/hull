/*
 * test_secret_env.c - the manifest's declared secrets leave the environment
 * for a sealed store that every "$VAR" resolver reads (H9).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "utest.h"
#include "hull/shared/secret_env.h"
#include "hull/host_match.h"

#include <stdlib.h>
#include <string.h>

/* The test's secret_env object routes unsetenv through this observer. It
 * checks the actual environment allocation after scrubbing and before libc
 * frees it; the production object still calls unsetenv directly. */
static size_t g_secret_len;
static int g_scrub_seen;
static int g_scrub_zero;

int hl_test_unsetenv(const char *name)
{
    if (strcmp(name, "HULL_T_SECRET_HOST") == 0) {
        const unsigned char *v = (const unsigned char *)getenv(name);
        g_scrub_seen = 1;
        g_scrub_zero = v != NULL;
        if (v) {
            for (size_t i = 0; i < g_secret_len; i++)
                if (v[i] != 0) g_scrub_zero = 0;
        }
    }
    return unsetenv(name);
}

UTEST(secret_env, capture_scrubs_the_environment_and_keeps_the_value)
{
    ASSERT_EQ(0, setenv("HULL_T_SECRET_HOST", "db.example.com", 1));
    ASSERT_EQ(0, setenv("HULL_T_PLAIN", "plain-value", 1));
    /* The string getenv returns is the environment block itself. */
    char *before = getenv("HULL_T_SECRET_HOST");
    ASSERT_TRUE(before != NULL);
    g_secret_len = strlen(before);
    g_scrub_seen = 0;
    g_scrub_zero = 0;

    /* Before the capture the lookup falls back to getenv. */
    ASSERT_STREQ("db.example.com", hl_secret_env_get("HULL_T_SECRET_HOST"));

    const char *names[] = { "HULL_T_SECRET_HOST", "HULL_T_UNSET_SECRET" };
    ASSERT_EQ(0, hl_secret_env_capture(names, 2));
    ASSERT_EQ(1, hl_secret_env_count());          /* the unset one is skipped */

    /* The observer checked the live allocation before unsetenv freed it. */
    ASSERT_TRUE(getenv("HULL_T_SECRET_HOST") == NULL);
    ASSERT_EQ(1, g_scrub_seen);
    ASSERT_EQ(1, g_scrub_zero);

    /* Still resolvable: directly, and through host_match's "$VAR". */
    ASSERT_STREQ("db.example.com", hl_secret_env_get("HULL_T_SECRET_HOST"));
    const char *pats[] = { "$HULL_T_SECRET_HOST" };
    ASSERT_EQ(1, hl_host_match_any_env(pats, 1, "db.example.com"));
    ASSERT_EQ(0, hl_host_match_any_env(pats, 1, "other.example.com"));

    /* A variable that is not a secret is read from the environment. */
    ASSERT_STREQ("plain-value", hl_secret_env_get("HULL_T_PLAIN"));
    ASSERT_STREQ("plain-value", getenv("HULL_T_PLAIN"));

    /* Once per process. */
    const char *again[] = { "HULL_T_PLAIN" };
    ASSERT_EQ(0, hl_secret_env_capture(again, 1));
    ASSERT_STREQ("plain-value", getenv("HULL_T_PLAIN"));
}

/* Negative control: the observer must reject an allocation that was not
 * scrubbed. This does not alter production capture behavior. */
UTEST(secret_env, observer_rejects_unscrubbed_value)
{
    ASSERT_EQ(0, setenv("HULL_T_SECRET_HOST", "not-zero", 1));
    g_secret_len = strlen("not-zero");
    g_scrub_seen = 0;
    g_scrub_zero = 1;
    ASSERT_EQ(0, hl_test_unsetenv("HULL_T_SECRET_HOST"));
    ASSERT_EQ(1, g_scrub_seen);
    ASSERT_EQ(0, g_scrub_zero);
    ASSERT_TRUE(getenv("HULL_T_SECRET_HOST") == NULL);
}

UTEST_MAIN();
