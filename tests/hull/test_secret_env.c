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

UTEST(secret_env, capture_scrubs_the_environment_and_keeps_the_value)
{
    ASSERT_EQ(0, setenv("HULL_T_SECRET_HOST", "db.example.com", 1));
    ASSERT_EQ(0, setenv("HULL_T_PLAIN", "plain-value", 1));
    /* The string getenv returns is the environment block itself. */
    char *before = getenv("HULL_T_SECRET_HOST");
    ASSERT_TRUE(before != NULL);
    size_t len = strlen(before);

    /* Before the capture the lookup falls back to getenv. */
    ASSERT_STREQ("db.example.com", hl_secret_env_get("HULL_T_SECRET_HOST"));

    const char *names[] = { "HULL_T_SECRET_HOST", "HULL_T_UNSET_SECRET" };
    ASSERT_EQ(0, hl_secret_env_capture(names, 2));
    ASSERT_EQ(1, hl_secret_env_count());          /* the unset one is skipped */

    /* Gone from the environment, and its old bytes overwritten. */
    ASSERT_TRUE(getenv("HULL_T_SECRET_HOST") == NULL);
    for (size_t i = 0; i < len; i++)
        ASSERT_EQ(0, (int)(unsigned char)before[i]);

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

UTEST_MAIN();
