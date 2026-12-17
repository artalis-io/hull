/*
 * secret_env.h - the manifest's declared secrets, out of the environment (H9).
 *
 * A `"$VAR"` reference (manifest hosts, databases.named, ssh, kv, ...) used to
 * be resolved with getenv at every use, so every declared secret stayed in the
 * process's environment block for its whole life, where an in-process leak of
 * that block or a core dump (an operator who turned H3's default off) carried
 * it. Once the manifest is known, each runner captures the variables declared
 * in `secrets` into a sealed, read-only store excluded from core dumps
 * (MADV_DONTDUMP on Linux), overwrites their values inside the environment
 * block and unsets them. Every `$VAR` resolver reads through
 * hl_secret_env_get, which answers from the store for a captured name and
 * falls back to getenv for anything else (and before the capture).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_SECRET_ENV_H
#define HL_SHARED_SECRET_ENV_H

/* Capture @p names (the manifest's `secrets`, @p count of them) into the
 * store and scrub them from the environment. Once per process: a second call
 * is a no-op returning 0. Call before any thread starts. A variable that is
 * not set is skipped. Returns 0, or -1 when the store cannot be made or
 * sealed (nothing is scrubbed then; the caller stops). */
int hl_secret_env_capture(const char *const *names, int count);

/* The value of @p name: the captured secret, else getenv(name). */
const char *hl_secret_env_get(const char *name);

/* Number of captured secrets (tests). */
int hl_secret_env_count(void);

#endif
