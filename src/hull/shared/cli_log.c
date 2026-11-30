/*
 * shared/cli_log.c - logging policy for `hull <subcommand>` (CLI mode).
 *
 * See include/hull/shared/cli_log.h for the policy and its rationale.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/shared/cli_log.h"

#include "hull/shared/term_escape.h"   /* hl_term_high_unit (audit 42) */
#include "hull/shared/json_term_safe.h"   /* hl_json_write_terminal_safe */
#include "hull/shared/log_record.h"
#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>

static int g_installed  = 0;
static int g_verbose    = 0;
static int g_app_phase  = 0;
/* Set once the server's logging policy takes over (see hl_cli_log_suspend).
 * Read on every record; written only from the single-threaded boot path
 * BEFORE hl_log_make_threadsafe + pool_create, so no worker can observe a
 * torn value. */
static int g_suspended  = 0;

int hl_cli_log_verbose(void)   { return g_verbose; }
int hl_cli_log_app_phase(void) { return g_app_phase; }
int hl_cli_log_suspended(void) { return g_suspended; }

void hl_cli_log_suspend(void) { g_suspended = 1; }

#ifdef HL_CLI_LOG_TEST_HOOKS
/* See the header: one-way in production, resettable only for tests. */
void hl_cli_log_reset_for_test(void) { g_suspended = 0; g_app_phase = 0; }
#endif

void hl_cli_log_set_app_phase(int on) { g_app_phase = on ? 1 : 0; }

int hl_cli_log_is_native_source(const char *file)
{
    if (!file || !*file) return 0;
    size_t n = strlen(file);
    /* Hull C call sites pass __FILE__ (".../foo.c" or ".../foo.h"). Script
     * call sites pass a Lua short_src ("./app.lua", "hull.build") or a JS
     * module name - never a C extension. */
    if (n >= 2 && file[n - 2] == '.' &&
        (file[n - 1] == 'c' || file[n - 1] == 'h'))
        return 1;
    return 0;
}

/* ── log.record: one bare JSON line (include/hull/shared/log_record.h) ── */

/* The marker a record carries as its log.c `file`. Compared by pointer, so
 * no script chunk name can claim it. */
static const char g_record_source[] = "[hull:record]";

const char *hl_log_record_source(void) { return g_record_source; }

static int is_record(const log_Event *ev)
{
    return ev->file == g_record_source;
}

/* A record's line (the JSON and its LF), the event's only argument. */
static void write_record(log_Event *ev, FILE *f)
{
    const char *line = va_arg(ev->ap, const char *);
    if (line) fwrite(line, 1, strlen(line), f);   /* one write, LF included */
}

typedef struct { char *p; size_t len, cap; } RecBuf;

static int recbuf_write(void *ctx, const char *data, size_t len)
{
    RecBuf *b = (RecBuf *)ctx;
    if (len > b->cap - b->len) return -1;
    memcpy(b->p + b->len, data, len);
    b->len += len;
    return 0;
}

int hl_log_record_emit(const char *json, size_t len)
{
    if (!json || len > HL_LOG_RECORD_MAX_BYTES) return -1;
    /* The writer's output escapes everything a terminal acts on, so the
     * terminal-safe pass rewrites nothing; it is applied all the same, and
     * room is left for its worst case (6 bytes per input byte). */
    RecBuf b = { NULL, 0, len * 6 };
    b.p = malloc(b.cap + 2);   /* + the LF and the NUL */
    if (!b.p) return -1;
    if (hl_json_write_terminal_safe(recbuf_write, &b, json, len) != 0) {
        free(b.p);
        return -1;
    }
    /* A raw CR / LF / tab between tokens would split the line: the writer
     * emits none, so this only guards the invariant. */
    for (size_t i = 0; i < b.len; i++)
        if (b.p[i] == '\n' || b.p[i] == '\r' || b.p[i] == '\t') b.p[i] = ' ';
    b.p[b.len++] = '\n';
    b.p[b.len] = '\0';
    /* Through log.c, so under the log lock and every installed callback
     * decides as for an INFO record; the callbacks below print it bare. */
    log_log(LOG_INFO, g_record_source, 0, "%s", b.p);
    free(b.p);
    return 0;
}

void hl_log_escape_line(const char *in, char *out, size_t outsz)
{
    static const char hex[] = "0123456789abcdef";
    if (!out || outsz == 0) return;
    size_t o = 0;
    const char *base = in ? in : "";
    size_t len = strlen(base);
    for (const char *p = base; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 0x80) {
            /* A C1 control (C2 80-9F) or a stray 0x80-0x9F as \xNN per byte,
             * other UTF-8 kept whole (audit 42; hl_term_high_unit). A unit
             * that does not fit ends the record: never half a character. */
            int esc;
            size_t n = hl_term_high_unit((const unsigned char *)p,
                                         len - (size_t)(p - base), &esc);
            size_t need = esc ? 4 * n : n;
            if (o + need >= outsz) break;
            for (size_t k = 0; k < n; k++) {
                unsigned char b = (unsigned char)p[k];
                if (esc) {
                    out[o++] = '\\';
                    out[o++] = 'x';
                    out[o++] = hex[b >> 4];
                    out[o++] = hex[b & 15];
                } else {
                    out[o++] = (char)b;
                }
            }
            p += n - 1;
            continue;
        }
        if (c == '\n' || c == '\r') {
            if (o + 2 >= outsz) break;
            out[o++] = '\\';
            out[o++] = c == '\n' ? 'n' : 'r';
        } else if ((c < 0x20 && c != '\t') || c == 0x7f) {
            /* ESC and the other controls as \xNN, as the wasm log escaper
             * writes them (audit 28): raw, an ESC sequence in app text
             * rewrote what a terminal showed of the log. */
            if (o + 4 >= outsz) break;
            out[o++] = '\\';
            out[o++] = 'x';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        } else {
            if (o + 1 >= outsz) break;
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

void hl_log_fputs_escaped(FILE *f, const char *s)
{
    /* The same rules as hl_log_escape_line - C0 / DEL, and since audit 42
     * the C1 controls and stray 0x80-0x9F bytes - from the one shared
     * writer (shared/term_escape.h). */
    if (!f) return;
    hl_term_fputs_line_escaped(f, s);
}

/* Lower-case level word for the terse default line ("warn", "error"). */
static const char *level_word(int level)
{
    const char *s = log_level_string(level);
    if (!s) return "log";
    if (strcmp(s, "TRACE") == 0) return "trace";
    if (strcmp(s, "DEBUG") == 0) return "debug";
    if (strcmp(s, "INFO")  == 0) return "info";
    if (strcmp(s, "WARN")  == 0) return "warn";
    if (strcmp(s, "ERROR") == 0) return "error";
    if (strcmp(s, "FATAL") == 0) return "fatal";
    return s;
}

/* `fmt` comes from log.c's callback API, not a literal; vsnprintf is doing
 * exactly what it is meant to. Same suppression as serve.c::hl_log_callback. */
static void cli_log_callback(log_Event *ev)
{
    FILE *f = (FILE *)ev->udata;

    /* Ownership handed to the server policy: go inert rather than emit a
     * second copy of every record in a different format. log.c cannot
     * unregister a callback, so this flag IS the removal. */
    if (g_suspended) return;

    /* A log.record line: app output, shown as an [app] INFO record is, and
     * bare. Not during the build-time app evaluation, even under --verbose
     * (a bare line cannot carry the [build-eval] marker). */
    if (is_record(ev)) {
        if (!g_app_phase) write_record(ev, f);
        return;
    }

    int native = hl_cli_log_is_native_source(ev->file);

    if (!g_verbose) {
        /* An app's own logging during build-time manifest extraction is an
         * artifact of the extraction mechanism - not build output. */
        if (g_app_phase) return;
        /* Hull-internal chatter below WARN is implementation detail. */
        if (native && ev->level < LOG_WARN) return;
        /* Script records keep INFO; TRACE/DEBUG stay internal either way. */
        if (!native && ev->level < LOG_INFO) return;
    }

    char raw[1024], msg[1024];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    vsnprintf(raw, sizeof(raw), ev->fmt, ev->ap);
#pragma GCC diagnostic pop
    hl_log_escape_line(raw, msg, sizeof msg);   /* one record, one line */

    if (g_verbose) {
        /* Full diagnostics: level, source coordinates, and an explicit marker
         * when the record came from user app code executed by a build tool. */
        /* The source field is a script's module name for a Lua / JS
         * record - the app's path as given - so it is escaped like the
         * message (audit 44). */
        char file[256];
        hl_log_escape_line(ev->file, file, sizeof file);
        fprintf(f, "%-5s %s:%d: %s%s\n",
                log_level_string(ev->level), file, ev->line,
                g_app_phase ? "[build-eval] " : "", msg);
    } else {
        fprintf(f, "hull: %s: %s\n", level_word(ev->level), msg);
    }
}

void hl_cli_log_init(int verbose)
{
    g_verbose = verbose ? 1 : 0;

    if (g_installed) return;   /* callbacks cannot be removed; register once */
    g_installed = 1;

    /* Filtering happens inside the callback (it depends on the record's
     * source domain and the app-phase flag, which log.c cannot express), so
     * register at TRACE and let the callback decide. */
    log_set_quiet(true);       /* silence log.c's built-in file:line stderr */
    log_set_level(LOG_TRACE);
    log_add_callback(cli_log_callback, stderr, LOG_TRACE);
}

/* The least level of a Hull-internal (C) record the line callback prints;
 * script records go by log.c's level alone. LOG_TRACE: no extra filter. Set
 * once, by the installer, before any worker thread exists. */
static int g_line_native_min = LOG_TRACE;

/* The plain per-record line (serve.c's server log, and the app.main runner):
 * time, level, message - every message CR / LF escaped (audit 27/28). */
static void line_callback(log_Event *ev)
{
    if (ev->level < g_line_native_min && hl_cli_log_is_native_source(ev->file))
        return;
    /* A log.record line: bare, no time or level (log_record.h). The
     * callback's own level (-l) already decided: INFO. */
    if (is_record(ev)) {
        write_record(ev, (FILE *)ev->udata);
        return;
    }

    char ts[16];
    ts[strftime(ts, sizeof(ts), "%H:%M:%S", ev->time)] = '\0';

    char raw[1024], msg[1024];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    vsnprintf(raw, sizeof(raw), ev->fmt, ev->ap);
#pragma GCC diagnostic pop
    hl_log_escape_line(raw, msg, sizeof msg);

#ifdef DEBUG
    char file[256];
    hl_log_escape_line(ev->file, file, sizeof file);   /* audit 44 */
    fprintf((FILE *)ev->udata, "%s %-5s %s:%d: %s\n",
            ts, log_level_string(ev->level), file, ev->line, msg);
#else
    fprintf((FILE *)ev->udata, "%s %-5s %s\n",
            ts, log_level_string(ev->level), msg);
#endif
}

void hl_log_install_line_callback(int level)
{
    hl_log_install_line_callback_ex(level, LOG_TRACE);
}

void hl_log_line_native_min_set(int native_min)
{
    g_line_native_min = native_min;
}

void hl_log_install_line_callback_ex(int level, int native_min)
{
    g_line_native_min = native_min;
    log_set_level(level);
    log_set_quiet(true);   /* log.c's own stderr callback prints raw text */
    log_add_callback(line_callback, stderr, level);
}
