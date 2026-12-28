/*
 * Behavioural repro for jart/cosmopolitan#1558, built WITHOUT any Hull code.
 *
 * charge() is the shape of Hull's hl_fs_charge: a thread-local scope whose
 * callback's result decides the branch. cosmocc 5.x turns the second load of
 * `tl` into `call __get_tls_<reg>`, which GCC schedules between the `test` of
 * the callback's result and the `jne` that reads it. libcosmo's helper
 * clobbers EFLAGS, so on Windows the branch goes the wrong way. On Linux
 * x86-64 the same binary runs correctly (measured 2026-12-26), so the CI runs
 * it on Windows. Kept in its own TU so the call cannot be inlined into main.
 */
#include <stdint.h>
typedef int (*fn_t)(void *, uint64_t);
typedef struct { fn_t fn; void *ud; int tripped; } scope_t;
static _Thread_local scope_t tl;
void begin(fn_t fn, void *ud) { tl.fn = fn; tl.ud = fn ? ud : 0; tl.tripped = 0; }
int charge(uint64_t units)
{
    if (tl.tripped) return 1;
    if (!tl.fn || units == 0) return 0;
    if (tl.fn(tl.ud, units) != 0) {
        tl.tripped = 1;
        return 1;
    }
    return 0;
}
