/* INV-18 bad: a module loaded outside the preload, after the sandbox. */
int load_segment_module(const char *name)
{
    char err[64];
    void *m = wasm_runtime_load(0, 0, err, sizeof err);
    return m ? 0 : -1;
}
