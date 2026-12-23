/* Restoring a header block outside the workaround. */
static inline void restore(KlHttpResponse *res, const char *keep, size_t n)
{
    memcpy(res->hdr_buf, keep, n);
}
