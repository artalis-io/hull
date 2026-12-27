/* See charge.c. Exit 0 and "ok" when charge() follows its callback; exit 1
 * and "MISCOMPILED" when a TLS helper's flags decided the branch instead. */
#include <stdint.h>
#include <stdio.h>
typedef int (*fn_t)(void *, uint64_t);
void begin(fn_t, void *);
int charge(uint64_t);
static int ret0(void *ud, uint64_t u) { (void)ud; (void)u; return 0; }
static int ret1(void *ud, uint64_t u) { (void)ud; (void)u; return 1; }
int main(void)
{
    int bad = 0, r;
    begin(ret0, 0); r = charge(64);
    printf("callback returns 0: charge() = %d (expected 0)\n", r); bad |= r != 0;
    begin(ret1, 0); r = charge(64);
    printf("callback returns 1: charge() = %d (expected 1)\n", r); bad |= r != 1;
    printf("%s\n", bad ? "MISCOMPILED" : "ok");
    return bad;
}
