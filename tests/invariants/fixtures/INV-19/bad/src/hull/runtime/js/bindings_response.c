/* Truncating the header block by hand outside the workaround. */
void drop_all(KlHttpResponse *res)
{
    res->hdr_len = 0;
}
