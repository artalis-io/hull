/*
 * test_req_owner.c - every function of shared/req_owner.h in every state,
 * against the tables of docs/design/gateway_server_gaps.md D1a, written out
 * here independently of the code.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "utest.h"
#include "hull/shared/req_owner.h"

enum { F, O, H, R, D, G, N, X = -1 };   /* X: refused, unchanged */

typedef int (*Fn)(HlReqOwner *);
typedef struct { const char *name; Fn fn; int to[N]; } Row;

/*                                              F  O  H  R  D  G */
static const Row ROWS[] = {
    { "take_op",    hl_owner_take_op,         { O, X, X, X, X, X } },
    { "undo_op",    hl_owner_undo_op,         { X, F, X, X, X, X } },
    { "op_resumed", hl_owner_op_resumed,      { X, F, X, X, X, X } },
    { "read_left",  hl_owner_read_left,       { X, F, X, X, X, X } },
    { "hold",       hl_owner_hold,            { H, X, X, X, X, X } },
    { "release",    hl_owner_release,         { X, X, R, X, X, X } },
    { "released",   hl_owner_released,        { X, X, X, D, X, X } },
    { "send",       hl_owner_send,            { D, X, X, X, X, X } },
    { "gone",       hl_owner_gone,            { X, G, G, G, X, X } },
};
#define NROWS ((int)(sizeof ROWS / sizeof ROWS[0]))

UTEST(req_owner, every_transition_in_every_state)
{
    for (int i = 0; i < NROWS; i++)
        for (int s = 0; s < N; s++) {
            HlReqOwner o = (HlReqOwner)s;
            int want = ROWS[i].to[s];
            EXPECT_EQ_MSG(ROWS[i].fn(&o), want != X, ROWS[i].name);
            EXPECT_EQ_MSG((int)o, want == X ? s : want, ROWS[i].name);
        }
    for (int i = 0; i < NROWS; i++) EXPECT_EQ(ROWS[i].fn(NULL), 0);
}

UTEST(req_owner, frame_end_table)
{
    /*                      F                  O                 H                 R  D  G */
    static const int over[N]    = { HL_FRAME_SEND, HL_FRAME_NOTHING, HL_FRAME_RELEASE,
        HL_FRAME_RUN_ONLY, HL_FRAME_RUN_ONLY, HL_FRAME_RUN_ONLY };
    static const int waiting[N] = { HL_FRAME_HOLD, HL_FRAME_NOTHING, HL_FRAME_NOTHING,
        HL_FRAME_NOTHING, HL_FRAME_NOTHING, HL_FRAME_NOTHING };
    for (int s = 0; s < N; s++) {
        EXPECT_EQ((int)hl_owner_frame_end((HlReqOwner)s, 1), over[s]);
        EXPECT_EQ((int)hl_owner_frame_end((HlReqOwner)s, 0), waiting[s]);
    }
}

/* Every sequence of up to 6 calls from FREE: nothing leaves DONE or GONE,
 * and the response is answered (send or released) at most once. */
static int walk(HlReqOwner o, int answers, int depth)
{
    if (answers > 1) return 0;
    if (depth == 0) return 1;
    for (int i = 0; i < NROWS; i++) {
        HlReqOwner n = o;
        int moved = ROWS[i].fn(&n);
        if ((o == HL_OWNER_DONE || o == HL_OWNER_GONE) && (moved || n != o)) return 0;
        int ans = moved && (ROWS[i].fn == hl_owner_send || ROWS[i].fn == hl_owner_released);
        if (!walk(n, answers + ans, depth - 1)) return 0;
    }
    return 1;
}
UTEST(req_owner, answered_at_most_once_and_never_regained)
{
    EXPECT_TRUE(walk(HL_OWNER_FREE, 0, 6));
}

UTEST(req_owner, predicates)
{
    static const int susp[N] = { 0, 1, 1, 1, 0, 0 }, has[N] = { 1, 1, 1, 0, 0, 0 };
    for (int s = 0; s < N; s++) {
        EXPECT_EQ(hl_owner_suspended((HlReqOwner)s), susp[s]);
        EXPECT_EQ(hl_owner_has_conn((HlReqOwner)s), has[s]);
    }
}

UTEST_MAIN();
