/* INV-18 bad: another WAMR loader entry point. */
int load_ex(const unsigned char *b, unsigned n)
{
    char err[64];
    void *m = wasm_runtime_load_ex((unsigned char *)b, n, 0, err, sizeof err);
    return m ? 0 : -1;
}
