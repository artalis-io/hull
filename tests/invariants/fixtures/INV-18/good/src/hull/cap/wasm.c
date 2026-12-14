/* INV-18 good: only the preload and hl_cap_wasm_load call wasm_runtime_load. */
static int preload_one(const char *name)
{
    char err[64];
    void *m = wasm_runtime_load(0, 0, err, sizeof err);
    return m != 0;
}

int hl_cap_wasm_load(const char *name)
{
    char err[64];
    void *m = wasm_runtime_load(0, 0, err, sizeof err);
    return m ? 0 : -1;
}
