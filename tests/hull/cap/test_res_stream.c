/*
 * test_res_stream.c - cap/res_stream.c state machine, on a response with no
 * HTTP/1.1 write target (the capture path the in-process test dispatch
 * takes). The transport path (backpressure, the writable edge, truncation,
 * a client hanging up) runs against a real server in
 * tests/e2e_stream_response.sh.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "utest.h"
#include "hull/cap/res_stream.h"

#include <keel/allocator.h>
#include <keel/http_response.h>

#include <stdlib.h>
#include <string.h>

static char *dup_bytes(const char *s)
{
    size_t n = strlen(s);
    char *p = malloc(n ? n : 1);
    memcpy(p, s, n);
    return p;
}

struct rs_fixture {
    KlAllocator    alloc;
    KlHttpResponse res;
};

UTEST_F_SETUP(rs_fixture)
{
    utest_fixture->alloc = kl_allocator_default();
    ASSERT_EQ(kl_http_response_init(&utest_fixture->res, &utest_fixture->alloc), 0);
}

UTEST_F_TEARDOWN(rs_fixture)
{
    (void)utest_result;
    kl_http_response_free(&utest_fixture->res);
}

/* No write target and capture refused: cannot stream. */
UTEST_F(rs_fixture, no_target_without_capture_is_unsupported)
{
    HlResStream s;
    EXPECT_EQ(hl_res_stream_begin(&s, &utest_fixture->res, 200, 0), -1);
}

UTEST_F(rs_fixture, capture_collects_and_ends_once)
{
    HlResStream s;
    ASSERT_EQ(hl_res_stream_begin(&s, &utest_fixture->res, 201, 1), 0);
    EXPECT_TRUE(s.capture);
    EXPECT_EQ(hl_res_stream_write(&s, dup_bytes(": queued\n\n"), 10, NULL, NULL), HL_RS_W_DONE);
    EXPECT_EQ(hl_res_stream_write(&s, dup_bytes("data: x\n\n"), 9, NULL, NULL), HL_RS_W_DONE);
    EXPECT_EQ(hl_res_stream_end(&s), 1);
    EXPECT_TRUE(s.state == HL_RS_ENDED);
    EXPECT_EQ(utest_fixture->res.status, 201);
    EXPECT_EQ(utest_fixture->res.body_len, (size_t)19);
    EXPECT_EQ(memcmp(utest_fixture->res.body, ": queued\n\ndata: x\n\n", 19), 0);
    /* Exactly one terminal: a second end, a fail and a retire do nothing. */
    EXPECT_EQ(hl_res_stream_end(&s), 0);
    hl_res_stream_fail(&s);
    hl_res_stream_retire(&s);
    EXPECT_TRUE(s.state == HL_RS_ENDED);
    /* A write after the end is refused, and its buffer is freed (ASan). */
    EXPECT_EQ(hl_res_stream_write(&s, dup_bytes("late"), 4, NULL, NULL), HL_RS_W_CLOSED);
    hl_res_stream_release(&s);
}

UTEST_F(rs_fixture, fail_is_terminal_and_refuses_writes)
{
    HlResStream s;
    ASSERT_EQ(hl_res_stream_begin(&s, &utest_fixture->res, 200, 1), 0);
    hl_res_stream_fail(&s);
    EXPECT_TRUE(s.state == HL_RS_FAILED);
    EXPECT_EQ(hl_res_stream_end(&s), 0);
    hl_res_stream_retire(&s);
    EXPECT_TRUE(s.state == HL_RS_FAILED);
    EXPECT_EQ(hl_res_stream_write(&s, dup_bytes("x"), 1, NULL, NULL), HL_RS_W_CLOSED);
    hl_res_stream_release(&s);
}

UTEST_F(rs_fixture, retire_is_terminal_and_drops_the_response)
{
    HlResStream s;
    ASSERT_EQ(hl_res_stream_begin(&s, &utest_fixture->res, 200, 1), 0);
    hl_res_stream_retire(&s);
    EXPECT_TRUE(s.state == HL_RS_CANCELLED);
    EXPECT_TRUE(s.res == NULL);
    EXPECT_EQ(hl_res_stream_end(&s), 0);
    hl_res_stream_release(&s);
}

UTEST(res_stream, piece_fits_capacity)
{
    /* Each piece plus its chunk framing (at most 20 bytes) fits. */
    size_t caps[] = { 3, 64, 65, 1024, 1u << 20 };
    for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++) {
        size_t p = hl_res_stream_piece(caps[i]);
        EXPECT_TRUE(p >= 1);
        if (caps[i] > 64) EXPECT_TRUE(p + 20 <= caps[i]);
    }
}

UTEST_MAIN()
