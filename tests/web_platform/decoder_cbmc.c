/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "hull/shared/utf8_decoder.h"
#include <assert.h>

extern uint8_t nondet_byte(void);
extern _Bool nondet_flag(void);

int main(void)
{
    uint8_t input[4], out[12];
    size_t n = nondet_byte();
    __CPROVER_assume(n <= 4);
    for (size_t i = 0; i < n; ++i) input[i] = nondet_byte();
    bool stream = nondet_flag(), fatal = nondet_flag(), ignore = nondet_flag(), seen = nondet_flag();
    HlDecoded r = hl_utf8_decode(input, n, out, stream, fatal, ignore, seen);
    assert(r.consumed <= n);
    assert(r.written <= r.consumed * 3);
    assert(n - r.consumed <= 3);
    if (!stream) assert(r.consumed == n);
    if (r.failed) assert(fatal && !r.written && !r.seen && r.consumed == n);
    if (r.consumed < n) {
        assert(stream && !r.failed);
        assert(input[r.consumed] >= 0xc2 && input[r.consumed] <= 0xf4);
    }
    if (n == 3 && input[0] == 0xef && input[1] == 0xbb && input[2] == 0xbf)
        assert(!r.failed && r.seen && r.written == ((seen || ignore) ? 3 : 0));
    if (n == 2 && input[0] == 0xe2 && input[1] == 65 && !fatal)
        assert(r.written == 4 && out[0] == 0xef && out[1] == 0xbf && out[2] == 0xbd && out[3] == 65);
#ifdef CHECK_REACHABILITY
    __CPROVER_cover(r.failed && stream);
    __CPROVER_cover(n - r.consumed == 3);
    __CPROVER_cover(r.written == 12);
    __CPROVER_cover(n == 3 && !r.failed && !r.written && r.seen && r.consumed == 3);
    __CPROVER_cover(n == 2 && input[0] == 0xe2 && input[1] == 65 && !fatal);
#endif
}
