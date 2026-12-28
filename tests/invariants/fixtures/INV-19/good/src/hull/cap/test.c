/* Reading the lines and comparing them is allowed outside res_headers.h. */
int copy_headers(const KlHttpResponse *res, char *out, size_t cap)
{
    if (!res->hdr_buf || res->hdr_len == 0 || res->hdr_len >= cap) return -1;
    memcpy(out, res->hdr_buf, res->hdr_len);
    return res->hdr_len == cap ? 1 : 0;
}
