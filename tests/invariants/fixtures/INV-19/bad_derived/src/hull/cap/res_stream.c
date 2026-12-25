/* Reading Keel's private derived-line bits outside the workaround. */
int derived_lines(const KlHttpResponse *res)
{
    return res->hdr_derived != 0;
}
