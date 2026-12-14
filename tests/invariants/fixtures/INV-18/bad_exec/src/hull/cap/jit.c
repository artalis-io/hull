/* INV-18 bad: Hull code mapping executable memory itself. */
#include <sys/mman.h>
void *make_code(unsigned long n)
{
    return mmap(0, n, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
