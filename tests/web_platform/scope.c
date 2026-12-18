/* Test-only route to the retained unit, independent of annotated declarations.
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include "hull/frontend/js_session.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int query(HlJsSession *s, const char *method, const char *src, const char *opts)
{
    char *out = NULL;
    size_t len = 0;
    int rc = hl_js_session_analyze(s, "hull:source:lextest", method,
        (const uint8_t *)src, strlen(src), "probe.js", opts, strlen(opts), &out, &len);
    if (out) puts(out);
    free(out);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    HlJsSession *s = hl_js_session_create(NULL);
    if (!s) return 2;
    /* Fresh session, first retained unit. Driver checks the returned ID. */
    int rc = query(s, "frontendAnalyze", argv[2],
                   strcmp(argv[1], "ts") == 0 ? "{\"lang\":\"ts\"}" : "{}");
    if (!rc) rc = query(s, "frontendScope", "", "{\"unitId\":1}");
    hl_js_session_destroy(s);
    return rc != 0;
}
