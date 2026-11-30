/*
 * module_resolver.c - Validate manifest.modules against the registry.
 *
 * Failure modes (all surface as a one-line error string in `errbuf`):
 *   - unknown module name
 *   - api_major mismatch
 *   - duplicate declaration
 *   - required capability section absent (fs/hosts/env)
 *   - module requires compile-time subsystem that is disabled
 *     (HL_ENABLE_DB / WASM / GPU)
 *   - internal dep not also declared
 *
 * Errors fire before the kernel sandbox is sealed; main.c is expected
 * to bail out of startup on -1.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "hull/module_resolver.h"
#include "hull/manifest.h"
#include "hull/runtime.h"  /* HlRuntime - import_tracker fields */
#include "hull/cap/gpu.h"  /* hl_gpu_feature_backends - composed-feature GPU cap */
#include "hull/cap/tui.h"  /* hl_tui_feature_present - composed-feature TUI cap */

#include <stdio.h>
#include <string.h>

/* ── Bitset operations ─────────────────────────────────────────────── */

#define BIT_WORD(i)   ((unsigned)(i) / 64u)
#define BIT_MASK(i)   ((uint64_t)1 << ((unsigned)(i) % 64u))
#define MAX_BITS      (HL_MODULE_BITSET_WORDS * 64)

static void set_bit(HlResolvedModuleSet *s, int i)
{
    if (i < 0 || i >= (int)MAX_BITS) return;
    s->bits[BIT_WORD(i)] |= BIT_MASK(i);
}

static bool get_bit(const HlResolvedModuleSet *s, int i)
{
    if (!s || i < 0 || i >= (int)MAX_BITS) return false;
    return (s->bits[BIT_WORD(i)] & BIT_MASK(i)) != 0;
}

static void set_optional_absent_bit(HlResolvedModuleSet *s, int i)
{
    if (i < 0 || i >= (int)MAX_BITS) return;
    s->optional_absent[BIT_WORD(i)] |= BIT_MASK(i);
}

static bool get_optional_absent_bit(const HlResolvedModuleSet *s, int i)
{
    if (!s || i < 0 || i >= (int)MAX_BITS) return false;
    return (s->optional_absent[BIT_WORD(i)] & BIT_MASK(i)) != 0;
}

void hl_module_set_clear(HlResolvedModuleSet *s)
{
    if (s) memset(s, 0, sizeof(*s));
}

bool hl_module_set_contains_index(const HlResolvedModuleSet *s, int i)
{
    return get_bit(s, i);
}

bool hl_module_set_contains_spec(const HlResolvedModuleSet *s,
                                  const HlModuleSpec *spec)
{
    return get_bit(s, hl_module_registry_index(spec));
}

bool hl_module_set_uses_internal_db(const HlResolvedModuleSet *set)
{
    /* A module that depends on one of these (auth-flows on session) has it
     * in the resolved set too. Attachment is not here: it keeps its tables on
     * the app connection unless databases.internal is declared. */
    static const char *const internal_modules[] = {
        "hull/web/middleware/session",
        "hull/web/middleware/rbac",
        "hull/web/middleware/totp",
        "hull/web/middleware/audit-log",
        "hull/web/middleware/idempotency",
        "hull/web/auth-flows",
        "hull/web/auth-health",
        NULL
    };
    if (!set) return true;
    for (int i = 0; internal_modules[i]; i++)
        if (hl_module_set_contains_name(set, internal_modules[i])) return true;
    return false;
}

bool hl_module_set_contains_name(const HlResolvedModuleSet *s,
                                  const char *canonical_name)
{
    return hl_module_set_contains_spec(s, hl_module_registry_find(canonical_name));
}

/* Whether the applied manifest admits gpu.* (audit 46): the ONE decision
 * serve.c, the app context (app.main runner, `hull test`, `hull agent`) and
 * the compile-helper stop all take. A gpu.devices list that names no valid
 * device refuses gpu outright: the extractor clears `gpu`, but with a
 * modules list the admit used to read the module set alone, and since
 * `gpu` was 0 no device restriction applied either - the app got every
 * device. Otherwise a modules list is authoritative (hull/gpu admitted);
 * without one the legacy `gpu = true` field (or no manifest) decides. */
bool hl_gpu_manifest_admit(const HlManifest *m, const HlResolvedModuleSet *s)
{
    if (!m || !m->present)
        return true;
    if (m->gpu_devices_invalid)
        return false;
    if (m->modules_declared)
        return s && hl_module_set_contains_name(s, "hull/gpu");
    return m->gpu != 0;
}

/* Whether the shader compile helper has anything to check: gpu.* admitted
 * AND the gpu.dynamic_shaders opt-in (audit 46: the helper stayed up for an
 * app that set the opt-in but was not admitted hull/gpu). */
bool hl_gpu_manifest_dynamic_shaders(const HlManifest *m,
                                     const HlResolvedModuleSet *s)
{
    return m && m->present && m->gpu_dynamic_shaders &&
           hl_gpu_manifest_admit(m, s);
}

bool hl_module_set_contains_short(const HlResolvedModuleSet *s,
                                   const char *name)
{
    return hl_module_set_contains_spec(s, hl_module_registry_find_short(name));
}

bool hl_module_set_optional_absent_spec(const HlResolvedModuleSet *s,
                                         const HlModuleSpec *spec)
{
    return get_optional_absent_bit(s, hl_module_registry_index(spec));
}

bool hl_module_set_optional_absent_name(const HlResolvedModuleSet *s,
                                         const char *canonical_name)
{
    return get_optional_absent_bit(
        s, hl_module_registry_index(hl_module_registry_find(canonical_name)));
}

int hl_module_set_count(const HlResolvedModuleSet *s)
{
    if (!s) return 0;
    int n = 0;
    for (int w = 0; w < HL_MODULE_BITSET_WORDS; w++) {
        uint64_t v = s->bits[w];
        while (v) { v &= v - 1; n++; }
    }
    return n;
}

/* ── Helpers ───────────────────────────────────────────────────────── */

/* Each ERR_* macro writes a single formatted error message into errbuf
 * (NUL-terminated, truncated to errlen) and evaluates to a statement.
 * Using macros over a varargs helper keeps every format string literal,
 * so the printf-format warning fires at the actual call site if a
 * mismatched format ever creeps in. */
#define ERR0(fmt) \
    do { if (errbuf && errlen) snprintf(errbuf, errlen, fmt); } while (0)
#define ERR1(fmt, a) \
    do { if (errbuf && errlen) snprintf(errbuf, errlen, fmt, (a)); } while (0)
#define ERR2(fmt, a, b) \
    do { if (errbuf && errlen) snprintf(errbuf, errlen, fmt, (a), (b)); } while (0)
#define ERR3(fmt, a, b, c) \
    do { if (errbuf && errlen) snprintf(errbuf, errlen, fmt, (a), (b), (c)); } while (0)
#define ERR4(fmt, a, b, c, d) \
    do { if (errbuf && errlen) snprintf(errbuf, errlen, fmt, (a), (b), (c), (d)); } while (0)

/* Capabilities the *build* provides (compile-time flags). */
/* Compile-time build caps: the subsystems the BASE (this binary's platform
 * lib) was compiled with. This is the build-TARGET cap set an app inherits by
 * linking the platform lib. It deliberately EXCLUDES the runtime feature hooks
 * (below), because those reflect what THIS binary composed/force-loaded for
 * ITSELF -- e.g. the hull toolchain force-loads the tui feature for its own
 * `--tui` commands, which an app it builds does NOT inherit. Composed features
 * are layered on per-build via hl_module_feature_cap (--with=X). */
static uint32_t build_compile_caps(void)
{
    uint32_t caps = 0;
#ifdef HL_ENABLE_DB
    caps |= HL_MOD_CAP_DB;
#endif
#ifdef HL_ENABLE_WASM
    caps |= HL_MOD_CAP_WASM;
#endif
#ifdef HL_ENABLE_GPU
    caps |= HL_MOD_CAP_GPU;
#endif
#ifdef HL_ENABLE_HTTP_CLIENT
    caps |= HL_MOD_CAP_HTTP_CLIENT;
    caps |= HL_MOD_CAP_NET;       /* the same flag compiles the socket layer */
#endif
#ifdef HL_ENABLE_HTTP_SERVER
    caps |= HL_MOD_CAP_HTTP_SERVER;
#endif
#ifdef HL_ENABLE_TUI
    caps |= HL_MOD_CAP_TUI;
#endif
#ifdef HL_ENABLE_IMAGE
    caps |= HL_MOD_CAP_IMAGE;
#endif
    return caps;
}

/* Full runtime caps: the compile-time base PLUS what THIS binary composed at
 * link (a weak feature hook overridden strong). Used by the APP's own
 * load-time resolver so a `hull build --with=X` binary self-admits hull/X. NOT
 * for build-targeting -- see build_compile_caps / hl_module_build_caps. */
static uint32_t build_provided_caps(void)
{
    uint32_t caps = build_compile_caps();
    /* A composed gpu feature (`hull build --with=gpu`) fills the base's weak
     * hl_gpu_feature_backends hook with a strong override returning the wgpu
     * backend. Report GPU so THIS composed binary admits hull/gpu at app load
     * even though HL_ENABLE_GPU was never compiled into the base. Plain base ->
     * weak 0 (adds nothing); monolithic HL_ENABLE_GPU -> already set above. */
    {
        size_t nfeat = 0;
        if (hl_gpu_feature_backends(&nfeat) && nfeat > 0)
            caps |= HL_MOD_CAP_GPU;
    }
    /* Same shape for the composed tui feature: its strong override of the
     * base's weak hl_tui_feature_present (default 0) returns 1, so a
     * `hull build --with=tui` binary admits hull/tui at app load. Plain base
     * -> 0 (adds nothing); monolithic HL_ENABLE_TUI -> already set above. */
    if (hl_tui_feature_present())
        caps |= HL_MOD_CAP_TUI;
    return caps;
}

/*
 * Map a composable-feature name to the build cap it provides, or 0 if the
 * feature contributes no module-gated capability. Lets `hull build --with=<f>`
 * tell the (base) build-tool resolver to admit modules the feature will supply,
 * even though the build-tool itself wasn't compiled with that subsystem. Today
 * The gpu feature carries HL_MOD_CAP_GPU and the tui feature HL_MOD_CAP_TUI;
 * duckdb rides on the always-present hull/db (a DSN scheme, no module gate) so
 * it maps to 0.
 */
uint32_t hl_module_feature_cap(const char *name)
{
    if (name && strcmp(name, "gpu") == 0)
        return HL_MOD_CAP_GPU;
    if (name && strcmp(name, "tui") == 0)
        return HL_MOD_CAP_TUI;
    return 0;
}

bool hl_module_needs_absent_build_cap(const HlModuleSpec *spec)
{
    if (!spec) return false;
    const uint32_t build_cap_mask = HL_MOD_CAP_DB | HL_MOD_CAP_WASM
                                    | HL_MOD_CAP_GPU | HL_MOD_CAP_HTTP
                                    | HL_MOD_CAP_TUI | HL_MOD_CAP_IMAGE
                                    | HL_MOD_CAP_NET;
    return (spec->required_caps & build_cap_mask & ~build_provided_caps()) != 0;
}

/* Human-readable name for a capability bit (for error messages). */
static const char *cap_label(uint32_t cap)
{
    switch (cap) {
    case HL_MOD_CAP_FS:          return "fs.read or fs.write";
    case HL_MOD_CAP_HOSTS:       return "hosts";
    case HL_MOD_CAP_ENV:         return "env";
    case HL_MOD_CAP_DB:          return "HL_ENABLE_DB (build-time)";
    case HL_MOD_CAP_WASM:        return "HL_ENABLE_WASM (build-time)";
    case HL_MOD_CAP_GPU:         return "HL_ENABLE_GPU (build-time)";
    case HL_MOD_CAP_HTTP_CLIENT: return "HL_ENABLE_HTTP_CLIENT (build-time)";
    case HL_MOD_CAP_HTTP_SERVER: return "HL_ENABLE_HTTP_SERVER (build-time)";
    case HL_MOD_CAP_HTTP:        return "HL_ENABLE_HTTP (build-time)";
    case HL_MOD_CAP_TUI:         return "HL_ENABLE_TUI (build-time)";
    case HL_MOD_CAP_IMAGE:       return "HL_ENABLE_IMAGE (build-time)";
    case HL_MOD_CAP_NET:         return "the outbound socket layer "
                                        "(HL_ENABLE_HTTP_CLIENT, build-time)";
    case HL_MOD_CAP_EXEC:        return "an exec section in the manifest";
    case HL_MOD_CAP_UNIX_SOCKET: return "net.unix_socket.paths in the manifest";
    default:                     return "unknown";
    }
}

uint32_t hl_module_build_caps(void)
{
    /* Build-TARGET caps: what an app inherits from the base platform lib
     * (compile-time only). Composed features are layered on via
     * hl_module_feature_cap(--with=X); the toolchain's own runtime force-loads
     * (e.g. the tui feature backing `hull ... --tui`) must NOT leak into the
     * apps it builds, so this uses build_compile_caps, not build_provided_caps. */
    return build_compile_caps();
}

/* ── Build flavors ─────────────────────────────────────────────────────
 *
 * Each flavor clears a subset of the build caps vs `full`. A NON-EMPTY asset
 * stem names a pre-built libhull_platform-<flavor>.a to link against; an EMPTY
 * asset marks a PRESET flavor -- it builds on the DEFAULT composable base and
 * only enforces the cleared caps (compose nothing extra). Since the composable
 * base drops HTTP/TLS/Keel and composes each back per app (docs/keel_feature.md),
 * a compute app on the default base already links zero HTTP/Keel/mbedTLS, so
 * `pure-compute` no longer needs a pre-built base -- it is a validation preset
 * (reject any HTTP-declaring app). Single source of truth for the resolver
 * target-caps, the platform-lib lookup, and listing.
 * Note: HL_MOD_CAP_HTTP == HTTP_CLIENT | HTTP_SERVER (the alias). pure-compute
 * clears NET too: it drops Keel, and the socket layer rides Keel. */
static const HlBuildFlavor BUILD_FLAVORS[] = {
    { "full",         0,                                "libhull_platform" },
    { "pure-compute", HL_MOD_CAP_HTTP | HL_MOD_CAP_NET, "" },
};

const HlBuildFlavor *hl_build_flavor_find(const char *name)
{
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof(BUILD_FLAVORS) / sizeof(BUILD_FLAVORS[0]); i++) {
        if (strcmp(BUILD_FLAVORS[i].name, name) == 0)
            return &BUILD_FLAVORS[i];
    }
    return NULL;
}

int hl_build_flavor_all(const HlBuildFlavor **out)
{
    if (out) *out = BUILD_FLAVORS;
    return (int)(sizeof(BUILD_FLAVORS) / sizeof(BUILD_FLAVORS[0]));
}

uint32_t hl_build_flavor_caps(const HlBuildFlavor *f, uint32_t base)
{
    return f ? (base & ~f->clear_caps) : base;
}

uint32_t hl_module_set_required_caps(const HlResolvedModuleSet *set)
{
    if (!set) return 0;
    uint32_t caps = 0;
    size_t total = 0;
    const HlModuleSpec *all = hl_module_registry_all(&total);
    for (size_t i = 0; i < total; i++) {
        if (hl_module_set_contains_index(set, (int)i))
            caps |= all[i].required_caps;
    }
    return caps;
}

/* Popcount without relying on a builtin (cosmo/older toolchains). */
static int popcount32(uint32_t v)
{
    int n = 0;
    while (v) { v &= v - 1; n++; }
    return n;
}

const HlBuildFlavor *hl_build_flavor_auto(uint32_t needed_caps)
{
    /* Pick the flavor clearing the most caps without clearing one the app
     * needs. Flavors only differ in the HTTP_SERVER / HTTP_CLIENT / NET bits,
     * so only those of `needed_caps` matter here; "full" (clears nothing) is
     * always a valid fallback. */
    const HlBuildFlavor *best = NULL;
    int best_bits = -1;
    size_t n = sizeof(BUILD_FLAVORS) / sizeof(BUILD_FLAVORS[0]);
    for (size_t i = 0; i < n; i++) {
        const HlBuildFlavor *f = &BUILD_FLAVORS[i];
        if (f->clear_caps & needed_caps) continue;   /* would drop a needed cap */
        int bits = popcount32(f->clear_caps);
        if (bits > best_bits) { best_bits = bits; best = f; }
    }
    return best;
}

/* ── The resolver ──────────────────────────────────────────────────── */

int hl_module_resolver_resolve(const HlManifest *manifest,
                                HlResolvedModuleSet *out,
                                char *errbuf, size_t errlen)
{
    return hl_module_resolver_resolve_caps(manifest, out,
                                           build_provided_caps(),
                                           errbuf, errlen);
}

int hl_module_resolver_resolve_caps(const HlManifest *manifest,
                                     HlResolvedModuleSet *out,
                                     uint32_t build_caps,
                                     char *errbuf, size_t errlen)
{
    if (!out) {
        ERR0("module resolver: null output");
        return -1;
    }
    hl_module_set_clear(out);

    /* Always seed the intrinsic core, even with no manifest. */
    size_t total = 0;
    const HlModuleSpec *all = hl_module_registry_all(&total);
    for (size_t i = 0; i < total; i++) {
        if (all[i].intrinsic) set_bit(out, (int)i);
    }

    /* No manifest, or manifest with no `modules` key: intrinsic only. */
    if (!manifest || !manifest->modules_declared) return 0;

    const uint32_t prov_build    = build_caps;
    const uint32_t build_cap_mask = HL_MOD_CAP_DB | HL_MOD_CAP_WASM
                                    | HL_MOD_CAP_GPU | HL_MOD_CAP_HTTP
                                    | HL_MOD_CAP_TUI | HL_MOD_CAP_IMAGE
                                    | HL_MOD_CAP_NET;

    /* Pass 1: look up each declared module + admit it. Detect unknown
     * names, version mismatches, duplicates, missing capabilities. */
    for (int i = 0; i < manifest->modules_count; i++) {
        const HlManifestModule *m = &manifest->modules[i];
        const HlModuleSpec *spec = hl_module_registry_find_short(m->name);

        if (!spec) {
            /* v0.2.0 rename table: explicit fix-it for the 20 modules
             * moved into the hull/web/ namespace. Hits before the
             * fuzzy-suggest path so users see "renamed to X in v0.2.0"
             * instead of the more vague "did you mean X?". Entries can
             * be removed after a few releases once the migration
             * window closes.
             *
             * Ordering note: this fires before the api_major check
             * below - a user declaring `cookie@99` gets the rename
             * hint, not a version-mismatch error. Intentional: the
             * rename is the dominant cause of name resolution failure
             * in v0.2.0; a misleading version mismatch would push the
             * user toward fixing the wrong thing. */
            static const struct { const char *old; const char *new; }
                V0_2_0_RENAMES[] = {
                {"hull/cookie",                   "hull/web/cookie"},
                {"hull/form",                     "hull/web/form"},
                {"hull/htmx",                     "hull/web/htmx"},
                {"hull/middleware/auth",          "hull/web/middleware/auth"},
                {"hull/middleware/cors",          "hull/web/middleware/cors"},
                {"hull/middleware/csp",           "hull/web/middleware/csp"},
                {"hull/middleware/csrf",          "hull/web/middleware/csrf"},
                {"hull/middleware/etag",          "hull/web/middleware/etag"},
                {"hull/middleware/health",        "hull/web/middleware/health"},
                {"hull/middleware/idempotency",   "hull/web/middleware/idempotency"},
                {"hull/middleware/inbox",         "hull/web/middleware/inbox"},
                {"hull/middleware/logger",        "hull/web/middleware/logger"},
                {"hull/middleware/outbox",        "hull/web/middleware/outbox"},
                {"hull/middleware/ratelimit",     "hull/web/middleware/ratelimit"},
                {"hull/middleware/rbac",          "hull/web/middleware/rbac"},
                {"hull/middleware/session",       "hull/web/middleware/session"},
                {"hull/middleware/transaction",   "hull/web/middleware/transaction"},
                {"hull/sse",                      "hull/web/sse"},
                {"hull/ws-client",                "hull/web/ws-client"},
                {"hull/ws-server",                "hull/web/ws-server"},
            };

            /* Normalize the input the same way find_short does: prepend
             * "hull/" if absent, so both "cookie" and "hull/cookie"
             * trigger the rename hint. */
            char canon[HL_MODULE_NAME_MAX];
            const char *check = m->name;
            if (strncmp(check, "hull/", 5) != 0) {
                int n = snprintf(canon, sizeof(canon), "hull/%s", check);
                if (n > 0 && (size_t)n < sizeof(canon)) check = canon;
            }
            for (size_t r = 0; r < sizeof(V0_2_0_RENAMES) / sizeof(V0_2_0_RENAMES[0]); r++) {
                if (strcmp(check, V0_2_0_RENAMES[r].old) == 0) {
                    ERR3("module '%s@%u' was renamed to '%s@1' in v0.2.0; "
                         "update app.manifest.modules (and any "
                         "require/import sites)",
                         m->name, (unsigned)m->api_major,
                         V0_2_0_RENAMES[r].new);
                    return -1;
                }
            }

            /* Folded into another module rather than renamed: there is no
             * new name to declare, only the module that now carries it. */
            if (strcmp(check, "hull/web/ws-stream") == 0) {
                ERR2("module '%s@%u' is now part of hull/ssh; declare "
                     "hull/ssh@1 and require 'hull.ssh.ws_stream'",
                     m->name, (unsigned)m->api_major);
                return -1;
            }

            const HlModuleSpec *guess = hl_module_registry_suggest(m->name);
            if (guess) {
                ERR3("unknown module '%s' in app.manifest.modules - "
                     "did you mean \"%s@%u\"? "
                     "(see `hull modules available` for the full list)",
                     m->name, guess->name, (unsigned)guess->api_major);
                return -1;
            }
            ERR1("unknown module '%s' in app.manifest.modules - "
                 "see `hull modules available` for the v1 set",
                 m->name);
            return -1;
        }

        if (spec->api_major != m->api_major) {
            ERR3("module '%s' requested api_major=%u, registry has %u",
                 spec->name, (unsigned)m->api_major,
                 (unsigned)spec->api_major);
            return -1;
        }

        int idx = hl_module_registry_index(spec);
        if (get_bit(out, idx)) {
            ERR1("module '%s' declared more than once in manifest.modules",
                 spec->name);
            return -1;
        }

        /* Build-time (compile flag) caps are hard-blocked at the
         * resolver - there's no per-call recovery once they're
         * compiled out. Manifest-side caps (fs.read/write, hosts, env)
         * are intentionally NOT checked here: the per-call cap layer
         * fails closed against an empty allowlist, and some module
         * surface (e.g. `fs.realpath`, future `fs.stat`) doesn't need
         * any path declared at all. Pairing the module with a section
         * is documentation, not a load-time requirement. */
        uint32_t need = spec->required_caps;
        uint32_t need_build = need & build_cap_mask;

        /* Walk the cap-bit space by index instead of shifting until
         * overflow. Cap bits are at indices 0..8 today (see
         * include/hull/module_registry.h); 32 iterations is a no-op
         * upper bound that lets the loop terminate without relying on
         * unsigned-wrap-to-zero. Counter is `bi` (not `i`) so it
         * doesn't shadow the outer manifest-modules loop counter. */
        for (int bi = 0; bi < 32; bi++) {
            uint32_t bit = 1u << bi;
            if (!(need_build & bit)) continue;
            if (!(prov_build & bit)) {
                /* Optional ("hull/gpu@1?"): the build lacks this cap, so SKIP
                 * the module (record it absent) instead of failing the whole
                 * resolve. require/import will yield nil/null for graceful
                 * fallback. A non-optional module here is still a hard error. */
                if (m->optional) {
                    set_optional_absent_bit(out, idx);
                    goto next_module;
                }
                ERR2("module '%s' requires %s, but it is disabled in "
                     "this hull build",
                     spec->name, cap_label(bit));
                return -1;
            }
        }

        /* Modules that require a manifest boolean field in addition to
         * a build-time subsystem. The build-time check above has
         * already passed; here we enforce the matching declaration.
         * Same shape as the GPU runtime-wiring check, but raised at
         * resolve time so apps see the error before reaching cap
         * code. */
        if ((spec->required_caps & HL_MOD_CAP_TUI) && !manifest->tui) {
            if (m->optional) {
                set_optional_absent_bit(out, idx);
                goto next_module;
            }
            ERR1("module '%s' requires the 'tui' capability in the "
                 "manifest (add `tui = true`)", spec->name);
            return -1;
        }
        /* The same for exec: hull/exec runs only commands the manifest's
         * `exec` section declares, so it needs one. */
        if ((spec->required_caps & HL_MOD_CAP_EXEC) && !manifest->exec_declared) {
            if (m->optional) {
                set_optional_absent_bit(out, idx);
                goto next_module;
            }
            ERR1("module '%s' requires an `exec` section in the manifest that "
                 "declares the commands it may run", spec->name);
            return -1;
        }
        /* The same for hull/net/unix-socket: it dials only the sockets
         * net.unix_socket.paths declares, so it needs at least one. */
        if ((spec->required_caps & HL_MOD_CAP_UNIX_SOCKET) &&
            manifest->unix_socket_path_count <= 0) {
            if (m->optional) {
                set_optional_absent_bit(out, idx);
                goto next_module;
            }
            ERR1("module '%s' requires net.unix_socket.paths in the manifest "
                 "(JS net.unixSocket.paths), listing the Unix-domain sockets it "
                 "may dial", spec->name);
            return -1;
        }

        set_bit(out, idx);
    next_module:;
    }

    /* Pass 2: auto-admit transitive deps of every admitted module.
     *
     * Policy (changed 2026-05-22): declaring a module implicitly admits
     * its registry-declared deps, recursively. The previous policy
     * required users to re-declare every transitive dep ("declared
     * jwt? add crypto too; declared email? add log + json + http-client
     * + smtp"), which produced unhelpful error chains and forced apps
     * declaring any stdlib middleware to list hull/log + hull/json
     * even though they're internal-only utility imports.
     *
     * Build-time caps of auto-admitted deps are re-checked so a
     * declared module can't transitively pull in a subsystem the
     * binary was compiled without (e.g. declaring `hull/email`
     * shouldn't smuggle hull/smtp into an HL_ENABLE_HTTP_CLIENT=0
     * build). Manifest-side caps (fs/hosts/env) stay gated at call
     * time as before - the module gate only controls import visibility.
     *
     * Walked as a fixed-point loop so deps-of-deps get admitted.
     * Bounded by total registry size; terminates when no new bits
     * flip in a pass. */
    size_t reg_count = 0;
    const HlModuleSpec *reg = hl_module_registry_all(&reg_count);
    int changed = 1;
    while (changed) {
        changed = 0;
        for (size_t idx = 0; idx < reg_count; idx++) {
            if (!get_bit(out, (int)idx)) continue;
            const HlModuleSpec *spec = &reg[idx];

            for (int j = 0; j < HL_MODULE_MAX_DEPS && spec->deps[j]; j++) {
                const HlModuleSpec *dep_spec =
                    hl_module_registry_find(spec->deps[j]);
                if (!dep_spec) {
                    /* Registry inconsistency - programming bug. */
                    ERR2("internal: module '%s' declares unknown dep '%s'",
                         spec->name, spec->deps[j]);
                    return -1;
                }
                int dep_idx = hl_module_registry_index(dep_spec);
                if (get_bit(out, dep_idx)) continue;  /* already in */

                /* Re-check build-time gates for the dep - auto-admit
                 * must not bypass HL_ENABLE_* requirements. Same
                 * counter-based loop as Pass 1 (see comment there). */
                uint32_t need_build = dep_spec->required_caps & build_cap_mask;
                for (int bi = 0; bi < 32; bi++) {
                    uint32_t bit = 1u << bi;
                    if (!(need_build & bit)) continue;
                    if (!(prov_build & bit)) {
                        ERR3("module '%s' transitively requires '%s', "
                             "which needs %s but it is disabled in this "
                             "hull build",
                             spec->name, dep_spec->name, cap_label(bit));
                        return -1;
                    }
                }
                if ((dep_spec->required_caps & HL_MOD_CAP_EXEC)
                        && !manifest->exec_declared) {
                    ERR2("module '%s' transitively requires '%s', which "
                         "needs an `exec` section in the manifest",
                         spec->name, dep_spec->name);
                    return -1;
                }
                if ((dep_spec->required_caps & HL_MOD_CAP_UNIX_SOCKET)
                        && manifest->unix_socket_path_count <= 0) {
                    ERR2("module '%s' transitively requires '%s', which "
                         "needs net.unix_socket.paths in the manifest",
                         spec->name, dep_spec->name);
                    return -1;
                }
                if ((dep_spec->required_caps & HL_MOD_CAP_TUI)
                        && !manifest->tui) {
                    ERR2("module '%s' transitively requires '%s', which "
                         "needs the 'tui' capability - add `tui = true` "
                         "to the manifest",
                         spec->name, dep_spec->name);
                    return -1;
                }

                set_bit(out, dep_idx);
                changed = 1;
            }
        }
    }

    return 0;
}

/* ── Pre-manifest import tracker ───────────────────────────────────── */

void hl_import_tracker_record(HlRuntime *rt, const char *canonical_name)
{
    if (!rt || !canonical_name) return;

    /* Dedup against the existing list - apps commonly require/import
     * the same module from multiple files, and we want each name to
     * appear at most once in the validation error. Linear scan is
     * fine; the registry is small. */
    for (int i = 0; i < rt->import_tracker_count; i++) {
        if (rt->import_tracker_names[i] == canonical_name) return;
        if (strcmp(rt->import_tracker_names[i], canonical_name) == 0) return;
    }
    /* A name not recorded is a name never checked: fail closed. */
    const int cap = (int)(sizeof(rt->import_tracker_names) /
                          sizeof(rt->import_tracker_names[0]));
    if (rt->import_tracker_count >= cap) {
        rt->import_tracker_overflow = 1;
        return;
    }
    rt->import_tracker_names[rt->import_tracker_count++] = canonical_name;
}

int hl_import_tracker_validate(const HlRuntime *rt,
                                const HlResolvedModuleSet *set,
                                char *errbuf, size_t errlen)
{
    if (!rt || !set) return 0;

    if (rt->import_tracker_overflow) {
        if (errbuf && errlen)
            snprintf(errbuf, errlen,
                     "too many distinct top-level imports to check against "
                     "app.manifest");
        return -1;
    }

    int missing_count = 0;
    const char *first_missing = NULL;
    for (int i = 0; i < rt->import_tracker_count; i++) {
        const char *name = rt->import_tracker_names[i];
        /* Optional-absent counts as satisfied: a top-level import of an
         * optional module the build lacks is allowed (it yields nil/null). */
        if (!hl_module_set_contains_name(set, name) &&
            !hl_module_set_optional_absent_name(set, name)) {
            if (!first_missing) first_missing = name;
            missing_count++;
        }
    }
    if (missing_count == 0) return 0;

    if (errbuf && errlen) {
        if (missing_count == 1) {
            snprintf(errbuf, errlen,
                     "module '%s' was imported at top-of-file but is not "
                     "declared in app.manifest. Add \"%s@1\" to the "
                     "modules array (or declare a module that auto-pulls "
                     "it via deps).",
                     first_missing, first_missing);
        } else {
            snprintf(errbuf, errlen,
                     "%d top-level imports are not declared in app.manifest "
                     "(first: '%s'). Add each to the modules array, or "
                     "declare a module that auto-pulls them via deps. "
                     "Run `hull modules available` for the full list.",
                     missing_count, first_missing);
        }
    }
    return -1;
}

/* ── TUI admission (audit 31) ────────────────────────────────────── */

void hl_tui_admit_resolved(const HlManifest *manifest,
                           const HlResolvedModuleSet *set)
{
    int on = manifest && manifest->tui && set &&
             hl_module_set_contains_name(set, "hull/tui");
    (void)hl_tui_admit_set(on);
}
