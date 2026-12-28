/* The one place Hull edits Keel's header lines (the temporary workaround). */
static inline void hl_res_header_remove(KlHttpResponse *res, const char *name)
{
    char *p = res->hdr_buf;
    size_t n = 4;
    memmove(res->hdr_buf, p + n, res->hdr_len - n);
    res->hdr_len -= n;
    int d = res->hdr_derived & 0xF;
    (void)d; (void)name;
}
