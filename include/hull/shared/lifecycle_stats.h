/*
 * shared/lifecycle_stats.h - live counts of a request's runtime objects, for
 * tests (the "complete reclamation" oracle). Kept in every build, read only
 * through hull._testLifecycleStats() under HULL_TEST_LIFECYCLE=1.
 *
 * Touched only by the thread holding the VM (the loop, or the VM thread with
 * the baton), so plain integers suffice. One instance per process (weak, so
 * every unit that includes this shares it).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_LIFECYCLE_STATS_H
#define HL_SHARED_LIFECYCLE_STATS_H

typedef struct HlLifecycleStats {
    long lives;          /* HlReqLife allocated, not yet freed */
    long lives_made;     /* every hl_req_life_new */
    long lives_ended;    /* each live -> not live, once per life */
    long runs;           /* JS HlJsRunOnce alive */
    long js_conts;       /* JS async continuations alive */
    long mp_conts;       /* JS multipart continuations alive */
    long lua_conts;      /* Lua async continuations alive */
    long holds;          /* JS hold ops alive */
    long async_ctxs;     /* HlAsyncCtx alive */
    long stale_active;   /* an entry began with another request still active */
    long streams;        /* res.stream() records alive (both runtimes) */
} HlLifecycleStats;

__attribute__((weak)) HlLifecycleStats hl_lifecycle;

#define HL_LC_ADD(field, n) ((void)(hl_lifecycle.field += (n)))

#include <stdio.h>
#include <stdlib.h>

/* At the end of teardown, under HULL_TEST_LIFECYCLE=1: one stderr line with
 * every live count, so a test can check shutdown reclaimed everything (all
 * zero). Numbers only. Prints nothing otherwise. */
static inline void hl_lifecycle_report_exit(void)
{
    const char *e = getenv("HULL_TEST_LIFECYCLE");
    if (!e || e[0] != '1' || e[1] != '\0') return;
    const HlLifecycleStats *s = &hl_lifecycle;
    fprintf(stderr, "[hull:lifecycle] at exit: lives=%ld runs=%ld js_conts=%ld "
            "mp_conts=%ld lua_conts=%ld holds=%ld async_ctxs=%ld "
            "unended=%ld streams=%ld\n", s->lives, s->runs, s->js_conts, s->mp_conts,
            s->lua_conts, s->holds, s->async_ctxs, s->lives_made - s->lives_ended,
            s->streams);
    fflush(stderr);
}

#endif /* HL_SHARED_LIFECYCLE_STATS_H */
