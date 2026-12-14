/*
 * hull_cap_wasm.c - WASM compute capability (WAMR)
 *
 * Module cache + WAMR lifecycle + call dispatch + host_call native.
 * Compute-only: NO WASI, NO I/O - pure functions only.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HL_ENABLE_WASM

#include "hull/cap/wasm.h"
#include "hull/cap/wasm_aot_stamp.h"
#include "hull/cap/wasm_buffer.h"
#include "hull/cap/wasm_data.h"
#include "hull/cap/wasm_spans.h"
#include "hull/cap/wasm_watchdog.h"
#include "hull/cap/run_watchdog.h"   /* hl_run_deadline_clamp_ms (§6.2) */
#include "hull/utils/alloc.h"
#include "hull/cap/audit.h"
#include "hull/cap/fs_resolve.h"
#include "hull/limits/wasm.h"
#include "hull/utils/macros.h"
#include <sh_seal_arena.h>
#include "hull/utils/seal_dup.h"
#include "hull/vfs.h"
#include "log.h"
#include "wasm_export.h"
/* Memory64 detection goes through the public accessor wasm_runtime_memory_is_memory64
 * (WAMR patch 0005), so this TU needs NO WAMR-internal header and NO WAMR
 * compile-time config (WASM_ENABLE_MEMORY64 etc.) -- the struct layout stays
 * entirely inside WAMR. See docs/memory64_dispatch_design.md (#318). */

#include <assert.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* WAMR is compiled uninstrumented under MSan (see patches/wamr/0006), so what
 * it writes - an export descriptor, the export's name in its own module
 * memory - carries no shadow, and reading it from this instrumented TU is a
 * false positive. The export walk below un-poisons exactly those bytes. */
#if defined(__has_feature)
#  if __has_feature(memory_sanitizer)
#    include <sanitizer/msan_interface.h>
#    define HL_WASM_UNPOISON_WAMR 1
#  endif
#endif

_Static_assert(sizeof(uint32_t) == 4, "WASM32 ABI requires 4-byte uint32_t");
_Static_assert(HL_WASM_CALLBACK_BUF_SIZE <= 65536,
               "callback buffer must fit on stack (max 64 KB)");

/* ── W^X / no runtime dynamic code ─────────────────────────────────────
 *
 * Hull's W^X policy forbids WAMR's JIT and Fast-JIT backends, which
 * generate native code into RWX pages at runtime. The interpreter (and
 * AOT artifacts produced at build time by `hull build` and embedded in
 * the VFS) are the only permitted execution modes.
 *
 * If a future Makefile change enables either JIT macro, fail at compile
 * time so the policy violation is loud and immediate. See docs/security.md
 * §3.A "Inject native code at runtime" and §4 for context.
 *
 * Loading an AOT artifact does map executable memory: WAMR's AOT loader
 * maps the code RW, relocates it, then makes it RX (aot_loader.c). The
 * Linux sandbox refuses executable mappings from phase 1 on (no prot_exec
 * promise; a refusal kills the process), so a built binary maps its
 * embedded AOT modules before phase 1 (hl_cap_wasm_preload_aot), and no
 * AOT is mapped after that. Instantiating and calling a module maps no
 * executable memory. */
#if defined(WASM_ENABLE_JIT) && WASM_ENABLE_JIT != 0
#error "Hull W^X policy forbids WAMR JIT. Build with WASM_ENABLE_JIT=0."
#endif
#if defined(WASM_ENABLE_FAST_JIT) && WASM_ENABLE_FAST_JIT != 0
#error "Hull W^X policy forbids WAMR Fast JIT. Build with WASM_ENABLE_FAST_JIT=0."
#endif

/* ── Architecture suffix for AOT lookup ────────────────────────────── */

static const char *wasm_arch_suffix(void)
{
#if defined(__x86_64__) || defined(_M_X64) || defined(__amd64__)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#else
    return NULL;
#endif
}

/* Classify a WAMR call exception as gas exhaustion. WAMR surfaces the
 * instruction-metering trap as an exception string, and the wording has drifted
 * across versions: the vendored WAMR (2.4.1) emits "instruction limit exceeded",
 * older builds used "instruction count". Match either token so a gas trap maps
 * to HL_WASM_ERR_GAS regardless of wording (WAMR exposes no gas-specific error
 * enum to key off instead). Both call paths route through here so the two stay
 * in lockstep. */
static int wasm_is_gas_exception(const char *exc)
{
    return exc && (strstr(exc, "instruction limit") ||
                   strstr(exc, "instruction count"));
}

/* The trap wasm_runtime_terminate() raises - the wall-clock watchdog's. */
static int wasm_is_timeout_exception(const char *exc)
{
    return exc && strstr(exc, "terminated by user") != NULL;
}

/* ── Thread-local callback context for host_call ───────────────────── */

/* Guest log quota of the current guest run (audit 41). */
typedef struct {
    int      active;
    uint32_t lines;
    uint64_t bytes;
    uint64_t suppressed;
} HlWasmLogQuota;

typedef struct {
    HlWasmCallbackFn fn;
    void            *ctx;
    /* Shared data segments visible to current call */
    const HlWasmSharedData *shared_data;  /* NULL = no shared data */
    /* Per-invocation mapped-span set visible to the current call (metadata query,
     * mapped-spans item E). Set for the call, cleared before span teardown. */
    const HlWasmSpanSet *spans;           /* NULL = no spans this call */
    /* Streaming I/O metadata (set by wasm_stream.c via set/clear helpers) */
    uint32_t stream_flags;       /* 0 when not streaming */
    uint32_t stream_chunk_index;
    /* The current guest run's log quota (audit 41). Thread-local
     * like the rest: each worker thread runs its own guest, and a nested
     * run (a callback that calls into WASM again) saves and restores it. */
    HlWasmLogQuota log;
} HlHostCallCtx;

static _Thread_local HlHostCallCtx tl_host_ctx;

/* Open a fresh log quota for one guest run; returns the one it replaces. */
static HlWasmLogQuota log_quota_open(void)
{
    HlWasmLogQuota saved = tl_host_ctx.log;
    memset(&tl_host_ctx.log, 0, sizeof tl_host_ctx.log);
    tl_host_ctx.log.active = 1;
    return saved;
}

/* End the run's quota: one record for the lines it dropped, then restore. */
static void log_quota_flush(void)
{
    if (tl_host_ctx.log.suppressed)
        log_warn("[wasm] suppressed %llu log lines (per-call quota: %d lines, "
                 "%d bytes)", (unsigned long long)tl_host_ctx.log.suppressed,
                 HL_WASM_LOG_MAX_LINES, HL_WASM_LOG_MAX_BYTES);
    memset(&tl_host_ctx.log, 0, sizeof tl_host_ctx.log);
}

static void log_quota_close(HlWasmLogQuota saved)
{
    log_quota_flush();
    tl_host_ctx.log = saved;
}

/* Restore the whole host-call ctx at the end of a call, its quota flushed. */
static void host_ctx_restore(const HlHostCallCtx *saved)
{
    log_quota_flush();
    tl_host_ctx = *saved;
}

/* Little-endian field stores for the wire record (host endianness may differ from
 * WASM's LE; write byte-explicit so the guest's offset decode is correct on any
 * host). */
static void store_u16le(uint8_t *p, uint16_t v)
{ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void store_u32le(uint8_t *p, uint32_t v)
{ for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void store_u64le(uint8_t *p, uint64_t v)
{ for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

/* A failed wasm_runtime_validate_app_addr sets an "out of bounds memory access"
 * exception on the instance; clearing it lets a bad-pointer query return a clean
 * -1 instead of trapping the whole call. The handler is entered only with no
 * exception pending (host_call_handler returns at once otherwise), so what is
 * cleared here is the validate's own - and only its exact "out of bounds" text,
 * never the watchdog's "terminated by user". The watchdog can still land in the
 * window between that entry check and the validate, which then overwrites the
 * terminate before it is cleared: the watchdog re-terminates a bound instance
 * until it is unbound (cap/wasm_watchdog.c), so the stop is delayed, not lost
 * (round-6 M1). */
static void clear_validate_oob_exception(wasm_module_inst_t inst)
{
    /* Copied under exception_lock (WAMR patch 0007): the watchdog thread may
     * write the buffer concurrently; get_exception hands back the live one. */
    char e[128];
    if (wasm_runtime_copy_exception(inst, e) && strstr(e, "out of bounds"))
        wasm_runtime_set_exception(inst, NULL);
}

/* ── host_call native implementation ───────────────────────────────── */

#ifdef HL_WASM_HOST_CALL_COUNTER
/* Process-global count of host_call boundary crossings from WASM. Compiled ONLY
 * into the mapped-span benchmark's private cap_wasm object (never production):
 * the bench uses it to prove, at runtime, that a hot scan loop makes ZERO host
 * calls (only the per-call SPAN_INFO setup does). Production host_call_handler
 * carries no counter and no atomic. See docs/mapped_span_benchmark_design.md D9. */
static _Atomic uint64_t hl_wasm_host_call_count = 0;

uint64_t hl_cap_wasm_host_call_count(void)
{
    return atomic_load_explicit(&hl_wasm_host_call_count, memory_order_relaxed);
}
#endif

static int32_t host_call_handler(wasm_exec_env_t exec_env,
                                 int32_t opcode, int32_t ptr, int32_t len)
{
#ifdef HL_WASM_HOST_CALL_COUNTER
    atomic_fetch_add_explicit(&hl_wasm_host_call_count, 1, memory_order_relaxed);
#endif
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(exec_env);

    /* An exception already pending here was raised from another thread - the
     * wall-clock watchdog's terminate, set while the guest ran up to this
     * call. Do nothing that could replace it (every validate below sets its
     * own on failure, and SPAN_INFO then clears that): return, and WAMR
     * unwinds on it as soon as this native call returns (round-6 M1). */
    if (wasm_runtime_copy_exception(inst, NULL))
        return -1;

    /* ptr is a wasm32 address: zero-extended, as SPAN_INFO's is. Cast
     * straight to uint64_t it was sign-extended, so a buffer at or above
     * 2 GiB was never found (audit 17). */
    if (opcode == HL_WASM_OP_LOG) {
        if (len > 0 && len < 4096) {
            /* Per-run quota (audit 41): past it a line costs a counter
             * increment - no validate, no escape, no write. Outside any
             * run's quota (no path Hull runs guest code by) it is dropped. */
            if (!tl_host_ctx.log.active ||
                tl_host_ctx.log.lines >= HL_WASM_LOG_MAX_LINES ||
                tl_host_ctx.log.bytes + (uint64_t)len > HL_WASM_LOG_MAX_BYTES) {
                if (tl_host_ctx.log.active) tl_host_ctx.log.suppressed++;
                return 0;
            }
            tl_host_ctx.log.lines++;
            tl_host_ctx.log.bytes += (uint64_t)len;
            if (!wasm_runtime_validate_app_addr(inst, (uint64_t)(uint32_t)ptr, (uint64_t)len))
                return -1;
            char *msg = wasm_runtime_addr_app_to_native(inst, (uint64_t)(uint32_t)ptr);
            if (msg) {
                /* Escaped (audit 26): CR / LF went out raw, so a guest wrote
                 * log lines of its choosing - a forged "[hull:...]" record. */
                char esc[4096];
                hl_cap_wasm_log_escape(msg, (size_t)len, esc, sizeof esc);
                log_info("[wasm] %s", esc);
            }
        }
        return 0;
    }

    if (opcode == HL_WASM_OP_CALLBACK) {
        if (!tl_host_ctx.fn)
            return -1;

        /* Extract callback ID from first 4 bytes of ptr data */
        if (len < 4)
            return -1;
        if (!wasm_runtime_validate_app_addr(inst, (uint64_t)(uint32_t)ptr, (uint64_t)len))
            return -1;

        uint8_t *data = wasm_runtime_addr_app_to_native(inst, (uint64_t)(uint32_t)ptr);
        if (!data)
            return -1;

        uint32_t cb_id_u = (uint32_t)data[0] | ((uint32_t)data[1] << 8)
                         | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
        if (cb_id_u > (uint32_t)INT_MAX)
            return -1;
        int cb_id = (int)cb_id_u;
        const void *cb_in = data + 4;
        size_t cb_in_len = (size_t)(len - 4);

        /* Callback receives input from WASM and returns a status code.
         * out_buf is provided for future use (host→guest data return)
         * but is not currently copied back to WASM linear memory -
         * only the integer return value is visible to the guest. */
        char out_buf[HL_WASM_CALLBACK_BUF_SIZE];
        int rc = tl_host_ctx.fn(cb_id, cb_in, cb_in_len,
                                out_buf, sizeof(out_buf), tl_host_ctx.ctx);
        if (rc < 0 || (uint32_t)rc > HL_WASM_CALLBACK_BUF_SIZE)
            return -1;
        return (int32_t)rc;
    }

    if (opcode == HL_WASM_OP_DATA_INFO) {
        const HlWasmSharedData *sd = tl_host_ctx.shared_data;
        if (!sd)
            return 0;
        /* ptr == -1: return segment count */
        if (ptr == -1)
            return (int32_t)sd->count;
        /* ptr >= 0: segment index */
        if (ptr < 0 || ptr >= sd->count)
            return 0;
        /* len=0: address low 32 bits, len=1: size low 32 bits,
         * len=2: address high 32 bits, len=3: size high 32 bits.
         * WASM32 plugins only need len=0/1 (high bits are zero).
         * Memory64 plugins use len=2/3 for full 64-bit values. */
        if (len == 0)
            return (int32_t)(uint32_t)sd->segments[ptr].wasm_addr;
        if (len == 1)
            return (int32_t)(uint32_t)sd->segments[ptr].size;
        if (len == 2)
            return (int32_t)(uint32_t)(sd->segments[ptr].wasm_addr >> 32);
        if (len == 3)
            return (int32_t)(uint32_t)(sd->segments[ptr].size >> 32);
        return -1;
    }

    if (opcode == HL_WASM_OP_SPAN_INFO) {
        /* Mapped-span metadata query (item E). `ptr` = dest record app offset,
         * `len` = span index (-1 => count query). See cap/wasm.h. */
        const HlWasmSpanSet *set = tl_host_ctx.spans;
        int count = set ? set->count : 0;
        if (len == -1)                       /* count query; ptr ignored */
            return (int32_t)count;
        if (len < 0 || len >= count)         /* out of range / no active set */
            return 0;

        /* `ptr` is an UNSIGNED 32-bit app offset (no sign extension). Read the
         * caller's advertised capacity from struct_size (offset 2, u16) first,
         * bound it, then validate the whole dest before writing. */
        uint64_t app = (uint64_t)(uint32_t)ptr;
        /* A failed validate sets a pending "out of bounds" exception on the
         * instance; clear it so a bad-pointer query returns a clean -1 rather than
         * poisoning the guest's call. */
        if (!wasm_runtime_validate_app_addr(inst, app, 4)) {
            clear_validate_oob_exception(inst);
            return -1;
        }
        uint8_t *p = wasm_runtime_addr_app_to_native(inst, app);
        if (!p)
            return -1;
        uint32_t cap = (uint32_t)p[HL_SPAN_META_OFF_STRUCTSZ]
                     | ((uint32_t)p[HL_SPAN_META_OFF_STRUCTSZ + 1] << 8);
        if (cap < 4 || cap > 4096)
            return -1;
        if (!wasm_runtime_validate_app_addr(inst, app, (uint64_t)cap)) {
            clear_validate_oob_exception(inst);
            return -1;
        }
        /* The record must lie in the instance's own linear memory.
         * validate_app_addr also accepts the shared heaps above it - and the
         * mapped spans are among them, read-only file mappings: a record
         * aimed at a span had the host write into it, which faulted the
         * whole process (or, for a writable mapping, wrote the file). */
        wasm_memory_inst_t mem = wasm_runtime_get_default_memory(inst);
        uint64_t lin = mem ? (uint64_t)wasm_memory_get_cur_page_count(mem) *
                             (uint64_t)wasm_memory_get_bytes_per_page(mem)
                           : 0;
        if (app > lin || (uint64_t)cap > lin - app)
            return -1;
        p = wasm_runtime_addr_app_to_native(inst, app);
        if (!p)
            return -1;

        /* Build the v1 record LE in a local buffer, then write min(cap, size). */
        const HlWasmSpan *s = &set->spans[len];
        uint8_t rec[HL_SPAN_META_V1_SIZE];
        memset(rec, 0, sizeof(rec));
        store_u16le(rec + HL_SPAN_META_OFF_VERSION, 1);
        store_u16le(rec + HL_SPAN_META_OFF_STRUCTSZ, HL_SPAN_META_V1_SIZE);
        store_u32le(rec + HL_SPAN_META_OFF_FLAGS, HL_SPAN_META_FLAG_RO);
        size_t nl = strnlen(s->name, sizeof(s->name) - 1);
        memcpy(rec + HL_SPAN_META_OFF_NAME, s->name, nl); /* rest stays NUL */
        store_u64le(rec + HL_SPAN_META_OFF_BASE, s->wasm_addr);
        store_u64le(rec + HL_SPAN_META_OFF_LEN,
                    s->buf ? (uint64_t)s->buf->len : 0);
        store_u64le(rec + HL_SPAN_META_OFF_FOFFSET,
                    s->buf ? s->buf->foffset : 0);
        size_t n = cap < HL_SPAN_META_V1_SIZE ? cap : HL_SPAN_META_V1_SIZE;
        memcpy(p, rec, n);
        return HL_SPAN_META_V1_SIZE; /* full required struct_size */
    }

    if (opcode == HL_WASM_OP_STREAM) {
        if (len == HL_WASM_STREAM_FLAGS)
            return (int32_t)tl_host_ctx.stream_flags;
        if (len == HL_WASM_STREAM_CHUNK_INDEX)
            return (int32_t)tl_host_ctx.stream_chunk_index;
        return -1;
    }

    return -1; /* unknown opcode */
}

/* The canonical template for WAMR's native-symbol table.  At init
 * time we memdup this into the seal arena (see hl_cap_wasm_init);
 * the runtime never touches the static copy.  WAMR qsorts the
 * table in place during full_init (wasm_native.c:283), so the
 * arena starts RW, is populated, used by full_init, and only THEN
 * sealed - once sealed it's mprotect-RO for the rest of process
 * lifetime, defeating any heap-write primitive against the
 * host_call dispatcher. */
static const NativeSymbol host_symbols_template[] = {
    { "host_call", (void *)(uintptr_t)host_call_handler, "(iii)i", NULL },
};

/* ── Module name validation ────────────────────────────────────────── */

static int validate_module_name(const char *name)
{
    if (!name || !name[0])
        return -1;
    if (strlen(name) > 255)
        return -1;
    for (const char *p = name; *p; p++) {
        if (*p == '/' || *p == '\\')
            return -1;
    }
    if (name[0] == '.')
        return -1;
    return 0;
}

/* ── Cache lookup ──────────────────────────────────────────────────── */

static HlWasmModule *cache_find(HlWasmCache *cache, const char *name)
{
    for (int i = 0; i < cache->count; i++) {
        if (strcmp(cache->modules[i].name, name) == 0)
            return &cache->modules[i];
    }
    return NULL;
}

HlWasmModule *hl_cap_wasm_module_lookup(HlWasmCache *cache, const char *name)
{
    if (!cache || !cache->initialized || !name)
        return NULL;
    /* cache->count / modules[] reads race with concurrent inserts under
     * C11; take the cache-level mutex (same as data_load's lookup). */
    pthread_mutex_lock(&cache->pool_mutex);
    HlWasmModule *mod = cache_find(cache, name);
    pthread_mutex_unlock(&cache->pool_mutex);
    return mod;
}

/* ── Instance pool ─────────────────────────────────────────────────── */

/* Attach the module's CURRENT segment chain to @p inst and count it. Caller
 * holds mod->mutex. On return @p ref says what the instance carries. Reading
 * the chain under the lock that segment changes take means the attach can
 * never pick up a chain a concurrent change is tearing down. 0, or -1 with
 * *err set (the instance then carries nothing of the module's). */
static int chain_attach_locked(HlWasmModule *mod, wasm_module_inst_t inst,
                               HlWasmChainRef *ref, const char **err)
{
    void *head = hl_wasm_chain_snapshot(mod->shared_data);
    ref->gen = mod->chain_gen;
    ref->attached = 0;
    if (!head)
        return 0;
    /* WAMR counts the attachments in a uint8 on the chain head: once it
     * wrapped, removing a segment freed a heap still attached. */
    if (mod->chain_attached >= HL_WASM_MAX_CHAIN_ATTACH) {
        log_error("[wasm] '%s': %d instances already hold its segments",
                  mod->name, mod->chain_attached);
        *err = "too_many_instances";
        return -1;
    }
    if (hl_wasm_attach_shared_heap(inst, head) != 0) {
        *err = "segment_attach_failed";
        return -1;
    }
    mod->chain_attached++;
    ref->attached = 1;
    return 0;
}

/* Undo whatever shared heap @p inst carries before it is deinstantiated -
 * WAMR's deinstantiate does NOT detach, so the chain head's attached_count
 * stayed raised by every instance destroyed attached (every failed call, every
 * large-heap call, every release into a full pool) until the uint8 wrapped.
 * A no-op when nothing is attached. Caller holds mod->mutex. */
static void chain_detach_locked(HlWasmModule *mod, wasm_module_inst_t inst,
                                const HlWasmChainRef *ref)
{
    wasm_runtime_detach_shared_heap(inst);
    if (ref->attached && mod->chain_attached > 0)
        mod->chain_attached--;
}

/* Drain all pooled instances for a module. Caller must hold mod->mutex. */
void hl_wasm_pool_drain(HlWasmModule *mod)
{
    HlWasmPool *pool = &mod->pool;
    for (int i = 0; i < pool->count; i++) {
        HlWasmPoolEntry *e = &pool->entries[i];
        /* Detach BEFORE deinstantiate (see chain_detach_locked): both the
         * unchain and the patch-0003 destroy of a segment require the chain
         * head's attached_count to be back at 0. */
        chain_detach_locked(mod, (wasm_module_inst_t)e->instance, &e->chain);
        wasm_runtime_destroy_exec_env((wasm_exec_env_t)e->exec_env);
        wasm_runtime_deinstantiate((wasm_module_inst_t)e->instance);
    }
    pool->count = 0;
}

/* Try to acquire a pooled instance matching (heap_size, stack_size) and
 * carrying the module's current chain. Returns 1 and fills out_* on hit, 0
 * on miss. Always snapshots the shared data pointer under mod->mutex. */
static int pool_acquire(HlWasmModule *mod,
                        uint32_t heap_size, uint32_t stack_size,
                        wasm_module_inst_t *out_inst,
                        wasm_exec_env_t *out_env,
                        wasm_function_inst_t *out_fn,
                        HlWasmChainRef *out_chain,
                        const HlWasmSharedData **out_sd)
{
    pthread_mutex_lock(&mod->mutex);
    *out_sd = mod->shared_data;
    HlWasmPool *pool = &mod->pool;
    for (int i = 0; i < pool->count; i++) {
        HlWasmPoolEntry *e = &pool->entries[i];
        if (e->heap_size == heap_size && e->stack_size == stack_size &&
            e->chain.gen == mod->chain_gen) {
            *out_inst  = (wasm_module_inst_t)e->instance;
            *out_env   = (wasm_exec_env_t)e->exec_env;
            *out_fn    = (wasm_function_inst_t)e->process_fn;
            *out_chain = e->chain;
            /* Swap-remove */
            pool->entries[i] = pool->entries[pool->count - 1];
            pool->count--;
            pthread_mutex_unlock(&mod->mutex);
            return 1;
        }
    }
    pthread_mutex_unlock(&mod->mutex);
    return 0;
}

static uint64_t linear_memory_bytes(wasm_module_inst_t inst);

/* The most linear memory a pooled instance of @p mod may hold: what the probe
 * instance had at load (initial memory, start function, an 8 KiB heap) plus
 * @p heap_size in pages and one page of alignment slack. 0 (nothing pools)
 * when the probe did not instantiate. */
static uint64_t pool_linear_bound(const HlWasmModule *mod, uint32_t heap_size)
{
    if (!mod->probe_linear_bytes) return 0;
    return mod->probe_linear_bytes +
           (hl_wasm_grow_pages(heap_size) + 1) * (uint64_t)HL_WASM_PAGE_BYTES;
}

/* Return an instance to the pool, or destroy it.
 * Pools only on success, small heaps, a free slot, and a chain generation
 * that is still current: an instance that was out of the pool (a zero-copy
 * result held it) across a segment change carries the old chain - or none -
 * and pooled, the next call ran without the segments DATA_INFO advertised.
 * Nor one that grew: pooling went by the heap_size asked for, never the
 * memory the instance holds after the call, so a guest that grew to ~4 GiB
 * was pooled holding it - up to HL_WASM_POOL_MAX of them per module, outside
 * every live-instance bound (audit 29). The zero-copy release (a WasmBuffer
 * that held the instance) comes through here too. */
void hl_wasm_pool_release(HlWasmCache *cache, HlWasmModule *mod,
                          void *inst_v, void *exec_env_v, void *process_fn_v,
                          uint32_t heap_size, uint32_t stack_size,
                          int success, HlWasmChainRef chain)
{
    (void)cache;
    wasm_module_inst_t inst = (wasm_module_inst_t)inst_v;
    wasm_exec_env_t exec_env = (wasm_exec_env_t)exec_env_v;

    pthread_mutex_lock(&mod->mutex);
    HlWasmPool *pool = &mod->pool;
    /* Carries the module chain exactly when the module has one: a spans-call
     * instance (never given the chain) must not be pooled while segments
     * exist, whatever its generation. */
    int want_chain = hl_wasm_chain_snapshot(mod->shared_data) != NULL;
    if (success && heap_size <= HL_WASM_POOL_HEAP_THRESHOLD &&
        chain.gen == mod->chain_gen && chain.attached == want_chain &&
        pool->count < HL_WASM_POOL_MAX &&
        linear_memory_bytes(inst) <= pool_linear_bound(mod, heap_size)) {
        /* Clear any stale exception before returning to pool */
        wasm_runtime_clear_exception(inst);
        HlWasmPoolEntry *e = &pool->entries[pool->count++];
        e->instance   = inst_v;
        e->exec_env   = exec_env_v;
        e->process_fn = process_fn_v;
        e->heap_size  = heap_size;
        e->stack_size = stack_size;
        e->chain      = chain;
        pthread_mutex_unlock(&mod->mutex);
        return;
    }
    chain_detach_locked(mod, inst, &chain);
    pthread_mutex_unlock(&mod->mutex);
    /* process_fn is owned by the instance - no separate cleanup needed */
    (void)process_fn_v;
    wasm_runtime_destroy_exec_env(exec_env);
    wasm_runtime_deinstantiate(inst);
}

/* ── Retained span sets (audit 44) ─────────────────────────────────── */

/* A span set whose teardown returned -1 still holds heaps WAMR may reference
 * and the mmap borrows under them (cap/wasm_spans.h). call_buf_impl and
 * instance_call_buf_run kept it in a stack variable that died at return, so
 * neither could ever be released. It now moves here, and runtime teardown
 * retries it. */
struct HlWasmRetainedSpans {
    struct HlWasmRetainedSpans *next;
    HlWasmSpanSet set;
};

static void span_set_finish(HlWasmCache *cache, HlWasmSpanSet *set)
{
    if (hl_wasm_span_set_teardown(set) == 0)
        return;
    struct HlWasmRetainedSpans *r = malloc(sizeof(*r));
    if (!r) {
        log_error("[wasm] out of memory keeping a span set whose teardown "
                  "failed: its mappings stay pinned");
        return;
    }
    r->set = *set;
    memset(set, 0, sizeof(*set));
    pthread_mutex_lock(&cache->pool_mutex);
    r->next = cache->retained_spans;
    cache->retained_spans = r;
    pthread_mutex_unlock(&cache->pool_mutex);
    log_warn("[wasm] span set kept for a teardown retry at shutdown");
}

/* Called by hl_cap_wasm_destroy with every instance gone: retry each retained
 * set; one that still fails is returned for release after WAMR is gone. */
static struct HlWasmRetainedSpans *retained_spans_retry(HlWasmCache *cache)
{
    struct HlWasmRetainedSpans *left = NULL;
    struct HlWasmRetainedSpans *r = cache->retained_spans;
    cache->retained_spans = NULL;
    while (r) {
        struct HlWasmRetainedSpans *next = r->next;
        if (hl_wasm_span_set_teardown(&r->set) == 0) {
            free(r);
        } else {
            r->next = left;
            left = r;
        }
        r = next;
    }
    return left;
}

/* After wasm_runtime_destroy nothing references a span heap any more: the
 * borrows can go (the mapping is unmapped once its owner closed it). */
static void retained_spans_release(struct HlWasmRetainedSpans *r)
{
    while (r) {
        struct HlWasmRetainedSpans *next = r->next;
        for (int i = 0; i < r->set.count; i++) {
            if (r->set.spans[i].buf)
                hl_cap_fs_mmap_release(r->set.spans[i].buf);
        }
        free(r);
        r = next;
    }
}

/* ── Init / Destroy ────────────────────────────────────────────────── */

int hl_cap_wasm_init(HlWasmCache *cache)
{
    if (!cache)
        return -1;

    memset(cache, 0, sizeof(*cache));

    /* Stage the NativeSymbol table in a seal arena.  Plain `static
     * const` won't work - WAMR's register_natives qsorts the table
     * in place during wasm_runtime_full_init (wasm_native.c:283),
     * which would SIGSEGV against rodata.  The arena starts RW, is
     * sorted by WAMR during init, then sealed below; subsequent
     * lookups (bsearch only) work fine against the RO mapping.
     *
     * Arena allocation: 1 page is plenty (host_symbols is tiny;
     * each NativeSymbol is ~40 bytes, we have one entry, the
     * mmap rounds up to a page regardless). */
    const size_t n_symbols = HL_ARRAY_LEN(host_symbols_template);
    ShSealArena *arena = calloc(1, sizeof(*arena));
    if (!arena) {
        log_error("[wasm] seal arena alloc failed");
        return -1;
    }
    if (sh_seal_arena_init(arena, sizeof(host_symbols_template),
                            "wasm-native-symbols") != 0) {
        log_error("[wasm] seal arena init failed");
        free(arena);
        return -1;
    }
    NativeSymbol *host_symbols = hl_seal_dup(
        arena, host_symbols_template, sizeof(host_symbols_template),
        _Alignof(NativeSymbol));
    if (!host_symbols) {
        log_error("[wasm] seal arena memdup failed");
        sh_seal_arena_destroy(arena);
        free(arena);
        return -1;
    }
    cache->native_arena = arena;

    RuntimeInitArgs init_args;
    memset(&init_args, 0, sizeof(init_args));

    /* Use system allocator (malloc/free) */
    init_args.mem_alloc_type = Alloc_With_System_Allocator;

    /* Hull's W^X policy: no JIT. The Makefile leaves WASM_ENABLE_JIT
     * and WASM_ENABLE_FAST_JIT undefined, and the _Static_assert above
     * fails the build if either is ever turned on. We leave
     * `init_args.running_mode` at Mode_Default (0); WAMR's auto-select
     * then decays to fast-interpreter for bytecode modules and the AOT
     * runtime for AOT modules - the two paths Hull supports. Forcing
     * Mode_Interp here would prevent AOT modules from executing. */
    /* init_args.running_mode left as Mode_Default */

    /* Register host_call as a native function under "env" module */
    init_args.native_module_name = "env";
    init_args.native_symbols = host_symbols;
    init_args.n_native_symbols = (uint32_t)n_symbols;

    if (!wasm_runtime_full_init(&init_args)) {
        log_error("[wasm] WAMR runtime init failed");
        sh_seal_arena_destroy(arena);
        free(arena);
        cache->native_arena = NULL;
        return -1;
    }

    /* The wall-clock watchdog binds to an instance while its start / ctor
     * functions run (WAMR patch 0007); install its hook before any
     * instantiation. */
    hl_wasm_watchdog_install();

    /* WAMR has now sorted host_symbols in place.  Seal the arena -
     * post-seal, the entire mapping is RO and any write fault. */
    if (sh_seal_arena_seal(arena) != 0) {
        log_error("[wasm] seal arena seal failed");
        wasm_runtime_destroy();
        sh_seal_arena_destroy(arena);
        free(arena);
        cache->native_arena = NULL;
        return -1;
    }

    if (pthread_mutex_init(&cache->pool_mutex, NULL) != 0) {
        log_error("[wasm] mutex init failed");
        wasm_runtime_destroy();
        sh_seal_arena_destroy(arena);
        free(arena);
        cache->native_arena = NULL;
        return -1;
    }
    if (pthread_cond_init(&cache->preload_cond, NULL) != 0) {
        log_error("[wasm] condition variable init failed");
        pthread_mutex_destroy(&cache->pool_mutex);
        wasm_runtime_destroy();
        sh_seal_arena_destroy(arena);
        free(arena);
        cache->native_arena = NULL;
        return -1;
    }
    cache->initialized = 1;
    log_debug("[wasm] WAMR runtime initialized (native symbols sealed)");
    return 0;
}

void hl_cap_wasm_destroy(HlWasmCache *cache)
{
    if (!cache || !cache->initialized)
        return;

    pthread_mutex_lock(&cache->pool_mutex);
    for (int i = 0; i < cache->count; i++) {
        HlWasmModule *m = &cache->modules[i];
        pthread_mutex_lock(&m->mutex);
        hl_wasm_pool_drain(m);
        hl_wasm_free_shared_data(m);
        if (m->module)
            wasm_runtime_unload((wasm_module_t)m->module);
        free(m->wasm_buf);
        pthread_mutex_unlock(&m->mutex);
        pthread_mutex_destroy(&m->mutex);
    }
    cache->count = 0;
    /* Preloaded AOT modules no load adopted. */
    for (int i = 0; i < cache->preloaded_count; i++) {
        if (cache->preloaded[i].module)
            wasm_runtime_unload((wasm_module_t)cache->preloaded[i].module);
        free(cache->preloaded[i].buf);
    }
    cache->preloaded_count = 0;
    cache->initialized = 0;
    struct HlWasmRetainedSpans *left = retained_spans_retry(cache);
    pthread_mutex_unlock(&cache->pool_mutex);

    pthread_cond_destroy(&cache->preload_cond);
    pthread_mutex_destroy(&cache->pool_mutex);
    wasm_runtime_destroy();
    retained_spans_release(left);
    /* Destroy the seal arena AFTER wasm_runtime_destroy so WAMR
     * can no longer dereference its node->native_symbols pointer
     * (g_native_symbols_list cleanup happens inside
     * wasm_runtime_destroy). */
    if (cache->native_arena) {
        sh_seal_arena_destroy(cache->native_arena);
        free(cache->native_arena);
        cache->native_arena = NULL;
    }
    log_debug("[wasm] WAMR runtime destroyed");
}

/* ── Load module ───────────────────────────────────────────────────── */

/* Round-6 M2: AOT code is bounded by the watchdog only through the terminate
 * check WAMR patch 0007 has wamrc emit at every loop header, and the same patch
 * stamps every AOT file it writes (cap/wasm_aot_stamp.h). An artifact without
 * the stamp - from a distro / Homebrew wamrc, an older ~/.hull/tools/wamrc, or
 * built elsewhere - would run an endless loop forever, so it is refused; the
 * caller falls back to the module's .wasm when there is one (the interpreter
 * is bounded by gas and by the watchdog alike). Audit 31: the stamp must also
 * record software bounds checks - Hull's runtime has no hardware bound check
 * (no guard region past linear memory), so AOT code without them loads and
 * stores host memory. Returns 1 when usable. */
static int aot_stamp_usable(const char *name, const uint8_t *buf, size_t len)
{
    int st = hl_aot_stamp_check(buf, len);
    if (st == HL_AOT_STAMP_OK)
        return 1;
    const char *why =
        st == HL_AOT_STAMP_NOT_AOT ? "it is not a WAMR AOT file" :
        st == HL_AOT_STAMP_OLD_VERSION
            ? "it was compiled by an older Hull wamrc (stale stamp)" :
        st == HL_AOT_STAMP_NO_BOUNDS
            ? "it was compiled without software bounds checks "
              "(--bounds-checks=1 --stack-bounds-checks=1), and Hull's runtime "
              "has no guard region to catch an out-of-bounds access"
            : "it was not compiled by Hull's patched wamrc (no terminate-check "
              "stamp), so the compute timeout could not stop its loops";
    log_error("[wasm] refusing the AOT artifact of module '%s': %s. Rebuild it "
              "with Hull's wamrc (`hull tools install wamrc`, or `make wamrc` "
              "from source) and `hull build` again; the module's .wasm, when "
              "present, runs in the interpreter meanwhile", name, why);
    return 0;
}

/* ── AOT preload (before the kernel sandbox) ───────────────────────── */

/* Index of name in the preload table, or -1. pool_mutex held. */
static int preload_find(const HlWasmCache *cache, const char *name)
{
    for (int i = 0; i < cache->preloaded_count; i++)
        if (strcmp(cache->preloaded[i].name, name) == 0)
            return i;
    return -1;
}

/* Add an entry in state st (pool_mutex held). Full table: not recorded;
 * the load then finds no entry and refuses the AOT all the same. */
static void preload_add_locked(HlWasmCache *cache, const char *name,
                               HlWasmPreloadState st, void *module,
                               uint8_t *buf, uint32_t buf_len,
                               const char *why)
{
    if (cache->preloaded_count >= HL_WASM_CACHE_MAX)
        return;
    HlWasmPreloaded *p = &cache->preloaded[cache->preloaded_count];
    memset(p, 0, sizeof(*p));
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->state = st;
    p->module = module;
    p->buf = buf;
    p->buf_len = buf_len;
    if (why)
        snprintf(p->why, sizeof(p->why), "%s", why);
    cache->preload_busy[cache->preloaded_count] = 0;
    cache->preloaded_count++;
}

/* How a load that adopted a preload hands it back. */
typedef enum {
    PRELOAD_PUT_BACK,   /* not used up (the run ran out of time): keep it,
                         * since it cannot be mapped again after the sandbox */
    PRELOAD_ADOPTED,    /* the cache owns the module now: drop the entry */
    PRELOAD_REFUSE,     /* refused: keep a tombstone so every later load
                         * reports the same, never another engine */
} PreloadRelease;

/* Release an adopted entry. For PRELOAD_REFUSE the caller frees the module
 * and buffer AFTER this (the entry no longer points at them). Wakes loads
 * waiting for the name. */
static void preload_release(HlWasmCache *cache, const char *name,
                            PreloadRelease how, const char *why)
{
    pthread_mutex_lock(&cache->pool_mutex);
    int i = preload_find(cache, name);
    if (i >= 0) {
        HlWasmPreloaded *p = &cache->preloaded[i];
        cache->preload_busy[i] = 0;
        if (how == PRELOAD_ADOPTED) {
            int last = cache->preloaded_count - 1;
            cache->preloaded[i] = cache->preloaded[last];
            cache->preload_busy[i] = cache->preload_busy[last];
            memset(&cache->preloaded[last], 0, sizeof(cache->preloaded[last]));
            cache->preload_busy[last] = 0;
            cache->preloaded_count = last;
        } else if (how == PRELOAD_REFUSE) {
            p->state = HL_WASM_PRELOAD_REFUSED;
            p->module = NULL;
            p->buf = NULL;
            p->buf_len = 0;
            snprintf(p->why, sizeof(p->why), "%s", why ? why : "refused");
        }
    }
    pthread_cond_broadcast(&cache->preload_cond);
    pthread_mutex_unlock(&cache->pool_mutex);
}

/* Map one module's AOT bytes (an embedded entry) into the preload table.
 * No guest code runs: wasm_runtime_load parses, maps and relocates. */
static int preload_one(HlWasmCache *cache, const char *name,
                       const uint8_t *data, size_t len, int as_wasm)
{
    if (validate_module_name(name) != 0 || len == 0 || len > UINT32_MAX)
        return 0;
    pthread_mutex_lock(&cache->pool_mutex);
    int have = preload_find(cache, name) >= 0 || cache_find(cache, name);
    int full = cache->preloaded_count >= HL_WASM_CACHE_MAX;
    pthread_mutex_unlock(&cache->pool_mutex);
    if (have)
        return 0;
    if (full) {
        log_error("[wasm] too many AOT modules to preload (max %d): '%s' "
                  "runs its .wasm, if any", HL_WASM_CACHE_MAX, name);
        return 0;
    }
    if (as_wasm ? hl_aot_stamp_check(data, len) != HL_AOT_STAMP_OK
                : !aot_stamp_usable(name, data, len)) {
        /* .aot.<arch>: logged, and the module's .wasm runs instead. AOT
         * saved as compute/<name>.wasm has no bytecode to fall back to. */
        if (as_wasm)
            log_error("[wasm] refusing module '%s': compute/%s.wasm holds AOT "
                      "code without the current Hull wamrc stamp (terminate "
                      "check and software bounds checks). Ship WebAssembly "
                      "bytecode as .wasm, and AOT compiled by Hull's wamrc as "
                      ".aot.<arch>", name, name);
        pthread_mutex_lock(&cache->pool_mutex);
        preload_add_locked(cache, name,
                           as_wasm ? HL_WASM_PRELOAD_REFUSED
                                   : HL_WASM_PRELOAD_FALLBACK, NULL, NULL, 0,
                           as_wasm ? "its compute/<name>.wasm holds AOT code "
                                     "without the current Hull wamrc stamp"
                                   : NULL);
        pthread_mutex_unlock(&cache->pool_mutex);
        return 0;
    }
    /* Raw malloc: WAMR borrows the buffer for the module's life. */
    uint8_t *buf = malloc(len);
    if (!buf)
        return 0;
    memcpy(buf, data, len);
    char error_buf[256];
    error_buf[0] = '\0';
    wasm_module_t module = wasm_runtime_load(buf, (uint32_t)len, error_buf,
                                             sizeof(error_buf));
    if (!module) {
        log_error("[wasm] failed to load AOT module '%s': %s", name,
                  error_buf);
        free(buf);
        char why[128];
        snprintf(why, sizeof(why), "its AOT code failed to load: %s",
                 error_buf);
        pthread_mutex_lock(&cache->pool_mutex);
        preload_add_locked(cache, name, HL_WASM_PRELOAD_REFUSED, NULL, NULL,
                           0, why);
        pthread_mutex_unlock(&cache->pool_mutex);
        return 0;
    }
    pthread_mutex_lock(&cache->pool_mutex);
    int added = cache->preloaded_count < HL_WASM_CACHE_MAX;
    if (added)
        preload_add_locked(cache, name, HL_WASM_PRELOAD_MAPPED, module, buf,
                           (uint32_t)len, NULL);
    pthread_mutex_unlock(&cache->pool_mutex);
    if (!added) {
        wasm_runtime_unload(module);
        free(buf);
        return 0;
    }
    return 1;
}

int hl_cap_wasm_preload_aot(HlWasmCache *cache, const struct HlVfs *app_vfs)
{
    if (!cache || !cache->initialized)
        return 0;
    const char *arch = wasm_arch_suffix();
    if (!arch || !app_vfs || !hl_vfs_embedded(app_vfs))
        return 0;

    char suffix[32];
    snprintf(suffix, sizeof(suffix), ".aot.%s", arch);
    const size_t slen = strlen(suffix);
    const HlEntry *first = NULL;
    int n = hl_vfs_prefix(app_vfs, "compute/", &first);
    int loaded = 0;
    for (int i = 0; i < n; i++) {
        const HlEntry *e = &first[i];
        if (!e->name || !e->data || e->len == 0)
            continue;
        const char *base = e->name + strlen("compute/");
        size_t blen = strlen(base);
        char name[256];
        if (blen > slen && strcmp(base + blen - slen, suffix) == 0) {
            /* compute/<name>.aot.<arch> */
            size_t nlen = blen - slen;
            if (nlen >= sizeof(name) || memchr(base, '/', nlen))
                continue;
            memcpy(name, base, nlen);
            name[nlen] = '\0';
        } else if (blen > 5 && strcmp(base + blen - 5, ".wasm") == 0 &&
                   e->len >= 4 &&
                   hl_aot_le32((const uint8_t *)e->data) == HL_AOT_FILE_MAGIC) {
            /* AOT bytes saved as compute/<name>.wasm (embedded only under
             * --trust-prebuilt-aot); a real .aot.<arch> takes precedence. */
            size_t nlen = blen - 5;
            if (nlen >= sizeof(name) || memchr(base, '/', nlen))
                continue;
            memcpy(name, base, nlen);
            name[nlen] = '\0';
            char aot_name[512];
            snprintf(aot_name, sizeof(aot_name), "compute/%s%s", name, suffix);
            if (hl_vfs_find(app_vfs, aot_name))
                continue;
        } else {
            continue;
        }
        loaded += preload_one(cache, name, (const uint8_t *)e->data, e->len,
                              blen > slen && strcmp(base + blen - slen,
                                                    suffix) == 0 ? 0 : 1);
    }
    if (loaded)
        log_info("[wasm] preloaded %d AOT module%s before the sandbox", loaded,
                 loaded == 1 ? "" : "s");
    return loaded;
}

void hl_cap_wasm_preload_drop(HlWasmCache *cache)
{
    if (!cache || !cache->initialized)
        return;
    pthread_mutex_lock(&cache->pool_mutex);
    for (int i = 0; i < cache->preloaded_count; i++) {
        HlWasmPreloaded *p = &cache->preloaded[i];
        if (cache->preload_busy[i] || p->state != HL_WASM_PRELOAD_MAPPED ||
            !p->module)
            continue;
        wasm_runtime_unload((wasm_module_t)p->module);
        free(p->buf);
        p->module = NULL;
        p->buf = NULL;
        p->buf_len = 0;
        p->state = HL_WASM_PRELOAD_REFUSED;
        snprintf(p->why, sizeof(p->why), "compute is not declared");
    }
    pthread_mutex_unlock(&cache->pool_mutex);
}

int hl_cap_wasm_load(HlWasmCache *cache, const char *name,
                     const struct HlVfs *app_vfs, const char *app_dir)
{
    if (!cache || !cache->initialized || !name)
        return HL_WASM_ERR_INTERNAL;

    if (validate_module_name(name) != 0) {
        log_error("[wasm] invalid module name '%s'", name);
        return HL_WASM_ERR_NOT_FOUND;
    }

    /* Already loaded: done. Checked under the lock (an unlocked read is a
     * data race). Without this every call - compute.async.call runs it on
     * the event loop per request - re-read the module (up to 256 MB),
     * re-loaded it and re-ran its ABI probe, only to discard the result at
     * the double-check below. */
    pthread_mutex_lock(&cache->pool_mutex);
    int already = cache_find(cache, name) != NULL;
    pthread_mutex_unlock(&cache->pool_mutex);
    if (already)
        return 0;

    uint8_t *buf = NULL;
    uint32_t buf_len = 0;
    int is_aot = 0;
    int aot_refused = 0;   /* an AOT artifact was found but lacks the stamp */
    wasm_module_t module = NULL;
    int adopted = 0;       /* module + buf came from the preload table */

    /* 0. A module mapped before the sandbox (hl_cap_wasm_preload_aot). A
     * load of the same name in progress (its probe runs unlocked) holds
     * the entry: wait for it to finish, put it back, or refuse it. */
    pthread_mutex_lock(&cache->pool_mutex);
    for (;;) {
        if (cache_find(cache, name)) {
            pthread_mutex_unlock(&cache->pool_mutex);
            return 0;
        }
        int pi = preload_find(cache, name);
        if (pi < 0)
            break;
        HlWasmPreloaded *pe = &cache->preloaded[pi];
        if (pe->state == HL_WASM_PRELOAD_REFUSED) {
            char why[128];
            snprintf(why, sizeof(why), "%s", pe->why);
            pthread_mutex_unlock(&cache->pool_mutex);
            log_error("[wasm] module '%s' is unavailable: %s", name, why);
            return HL_WASM_ERR_LOAD;
        }
        if (pe->state == HL_WASM_PRELOAD_FALLBACK) {
            aot_refused = 1;   /* stamp refused at preload (logged then) */
            break;
        }
        if (!cache->preload_busy[pi]) {
            cache->preload_busy[pi] = 1;
            module = (wasm_module_t)pe->module;
            buf = pe->buf;
            buf_len = pe->buf_len;
            is_aot = 1;
            adopted = 1;
            break;
        }
        pthread_cond_wait(&cache->preload_cond, &cache->pool_mutex);
    }
    pthread_mutex_unlock(&cache->pool_mutex);

    /* 1. AOT the preload did not map (compute/<name>.aot.<arch>) is never
     * mapped here: after the sandbox it killed the process, and a cache
     * that missed the preload must fail closed, not map. The module runs
     * its .wasm, or is refused. */
    const char *arch = wasm_arch_suffix();
    if (!adopted && !aot_refused && arch && app_vfs) {
        char aot_name[512];
        snprintf(aot_name, sizeof(aot_name), "compute/%s.aot.%s", name, arch);
        const HlEntry *e = hl_vfs_find(app_vfs, aot_name);
        if (e && e->data && e->len > 0) {
            log_error("[wasm] module '%s': its AOT code was not mapped before "
                      "the sandbox (hl_cap_wasm_preload_aot) and is never "
                      "mapped after it", name);
            aot_refused = 1;
        }
    }

    /* 2. Try WASM from VFS: compute/<name>.wasm */
    if (!adopted && !buf && app_vfs) {
        char wasm_name[512];
        snprintf(wasm_name, sizeof(wasm_name), "compute/%s.wasm", name);
        const HlEntry *e = hl_vfs_find(app_vfs, wasm_name);
        if (e && e->data && e->len > 0) {
            /* Raw malloc required: wasm_runtime_load takes ownership and calls free() */
            buf = malloc(e->len);
            if (buf) {
                memcpy(buf, e->data, e->len);
                buf_len = e->len;
                log_debug("[wasm] loaded module '%s' from VFS (%u bytes)",
                          name, buf_len);
            }
        }
    }

    /* The filesystem step is for development only. A built binary (its
     * app files embedded) runs the modules it was built with: it used to
     * fall back to <cwd>/compute/<name>.aot.<arch> - native code, loaded
     * outside the WASM sandbox and outside any signature - for a name it
     * did not embed. And under --verify-sig every byte read from disk must
     * be a signed file (hl_vfs_disk_gate_check). */
    int disk_ok = !hl_vfs_embedded(app_vfs);

    /* No AOT is ever read from disk (audit 19). A compute/<name>.aot.<arch>
     * in the app tree is native code from whoever wrote the tree - a cloned
     * repository - and the stamp only says it CLAIMS to come from Hull's
     * wamrc (wasm_aot_stamp.h), so `hull dev` / `hull test` ran it as the
     * user, outside the WASM sandbox. In development a module runs its
     * .wasm in the interpreter; AOT comes only embedded, from `hull build`,
     * which compiles it with its own wamrc. */

    /* 3. Filesystem WASM fallback: <app_dir>/compute/<name>.wasm */
    if (!adopted && !buf && disk_ok && app_dir) {
        /* Opened under the app root (audit 24): a plain fopen followed a
         * symlink anywhere, blocked on a FIFO, and took any file type. The
         * module loaders' containment re-roots a symlink and refuses a
         * leaf that is not a regular file, opened O_NONBLOCK. */
        char relpath[600];
        int n = snprintf(relpath, sizeof(relpath), "compute/%s.wasm", name);
        int rel_ok = n > 0 && (size_t)n < sizeof(relpath);
        /* A pipeline generation entry shadows the file (shared/
         * generation.h): its checked bytes are the module, and the file is
         * not read. Bytecode only, as from disk. */
        const HlEntry *ov = rel_ok ? hl_vfs_overlay_find(relpath) : NULL;
        if (ov) {
            if (ov->len >= 4 && hl_aot_le32(ov->data) == HL_AOT_FILE_MAGIC) {
                log_error("[wasm] refusing module '%s': the pipeline "
                          "generation's compute/%s.wasm holds AOT code", name,
                          name);
                return HL_WASM_ERR_LOAD;
            }
            if (ov->len > 0 && (uint64_t)ov->len < HL_WASM_MAX_IO_SIZE) {
                buf = malloc(ov->len);
                if (buf) {
                    memcpy(buf, ov->data, ov->len);
                    buf_len = ov->len;
                    log_debug("[wasm] loaded module '%s' from the pipeline "
                              "generation (%u bytes)", name, buf_len);
                }
            }
        }
        FILE *f = (rel_ok && !ov) ? hl_fs_fopen_read(app_dir, relpath) : NULL;
        if (f) {
            long fsize = -1;
            if (fseek(f, 0, SEEK_END) == 0) {
                fsize = ftell(f);
                if (fseek(f, 0, SEEK_SET) != 0) fsize = -1;
            }
            if (fsize > 0 && (uint64_t)fsize < HL_WASM_MAX_IO_SIZE
                && (uint64_t)fsize <= UINT32_MAX) {
                /* Raw malloc: the module cache keeps this buffer for the module's
                 * life (wasm_runtime_load does NOT take it) and free()s it at
                 * unload - see the cache insert below. */
                buf = malloc((size_t)fsize);
                if (buf) {
                    size_t nr = fread(buf, 1, (size_t)fsize, f);
                    if (nr == (size_t)fsize &&
                        hl_vfs_disk_gate_check(relpath, buf, nr) != 0) {
                        log_error("[wasm] refusing compute/%s.wasm: not a signed "
                                  "file (--verify-sig)", name);
                        free(buf);
                        fclose(f);
                        return HL_WASM_ERR_LOAD;
                    }
                    if (nr == (size_t)fsize && nr >= 4 &&
                        hl_aot_le32(buf) == HL_AOT_FILE_MAGIC) {
                        /* AOT code saved under the .wasm name: native code
                         * from disk all the same, stamp or none. */
                        log_error("[wasm] refusing module '%s': compute/%s.wasm "
                                  "holds AOT code, which is never loaded from "
                                  "disk. Ship WebAssembly bytecode as .wasm; "
                                  "`hull build` compiles the AOT", name, name);
                        free(buf);
                        fclose(f);
                        return HL_WASM_ERR_LOAD;
                    }
                    if (nr == (size_t)fsize) {
                        buf_len = (uint32_t)fsize;
                        log_debug("[wasm] loaded module '%s' from disk (%u bytes)",
                                  name, buf_len);
                    } else {
                        free(buf);
                        buf = NULL;
                    }
                }
            }
            fclose(f);
        }
    }

    if (!buf) {
        if (aot_refused) {
            log_error("[wasm] module '%s': no .wasm to fall back to", name);
            return HL_WASM_ERR_LOAD;
        }
        log_warn("[wasm] module '%s' not found", name);
        return HL_WASM_ERR_NOT_FOUND;
    }

    /* WAMR picks its loader by the magic, not the name: AOT bytes saved as
     * compute/<name>.wasm (`wamrc -o x.wasm`, a "precompiled" plugin) loaded
     * as native code with is_aot = 0, past the stamp check the .aot.<arch>
     * step makes (round 7). Classify by the bytes; such a module has no
     * bytecode to fall back to, so an unstamped one is refused. Only an
     * embedded one gets here (step 3 refuses one read from disk), which a
     * build embeds only under --trust-prebuilt-aot. */
    /* AOT bytes saved as compute/<name>.wasm that the preload did not map
     * (stamp refused, or not embedded): never mapped here either. */
    if (!is_aot && buf_len >= 4 && hl_aot_le32(buf) == HL_AOT_FILE_MAGIC) {
        log_error("[wasm] refusing module '%s': compute/%s.wasm holds AOT "
                  "code that was not mapped before the sandbox", name, name);
        free(buf);
        return HL_WASM_ERR_LOAD;
    }
    /* Load into WAMR (an adopted preload is loaded already) */
    char error_buf[256];
    if (!adopted)
        module = wasm_runtime_load(buf, buf_len, error_buf, sizeof(error_buf));
    if (!module) {
        log_error("[wasm] failed to load module '%s': %s", name, error_buf);
        free(buf);
        return HL_WASM_ERR_LOAD;
    }

    /* A module that supplies its own allocator is refused (audit 23). WAMR
     * looks for function exports named malloc / free (or AssemblyScript's
     * __new with __retain / __pin, and __release / __unpin) and, when it
     * finds them, inserts no app heap: every wasm_runtime_module_malloc Hull
     * makes for a call's input and output then runs the guest's malloc and
     * returns memory_data + the offset it handed back, unchecked - a hostile
     * guest aimed the host's memcpy outside linear memory - and every
     * module_free runs guest code too, outside the call's watch (an AOT
     * guest is not gas-metered either, so a looping free hung the thread).
     * Hull's compute ABI exports only hull_process / hull_version / memory
     * and allocates from the runtime's app heap; refusing by name, whatever
     * the signature, keeps WAMR's own detection from ever matching. */
    {
        static const char *const alloc_exports[] = {
            "malloc", "free", "__new", "__retain", "__release",
            "__pin", "__unpin",
        };
        int32_t nexp = wasm_runtime_get_export_count(module);
        for (int32_t i = 0; i < nexp; i++) {
            wasm_export_t ex;
            wasm_runtime_get_export_type(module, i, &ex);
#ifdef HL_WASM_UNPOISON_WAMR
            __msan_unpoison(&ex, sizeof ex);
            if (ex.name) __msan_unpoison_string(ex.name);
#endif
            if (ex.kind != WASM_IMPORT_EXPORT_KIND_FUNC || !ex.name)
                continue;
            for (size_t k = 0;
                 k < sizeof(alloc_exports) / sizeof(alloc_exports[0]); k++) {
                if (strcmp(ex.name, alloc_exports[k]) != 0)
                    continue;
                log_error("[wasm] refusing module '%s': it exports its own "
                          "allocator function '%s'. Hull compute modules must "
                          "use the runtime's app heap; do not export malloc / "
                          "free (or __new / __retain / __release / __pin / "
                          "__unpin)", name, ex.name);
                if (adopted)
                    preload_release(cache, name, PRELOAD_REFUSE,
                                    "it exports its own allocator function");
                wasm_runtime_unload(module);
                free(buf);
                return HL_WASM_ERR_LOAD;
            }
        }
    }

    /* Probe ABI version and Memory64 flag before taking the lock. The probe
     * runs guest code - the module's own start / ctor functions at
     * instantiation, then hull_version - on whatever thread loads the module
     * (the event loop), so all of it runs under the wall-clock watchdog: gas
     * meters only the interpreter, and nothing meters a start function. */
    uint32_t abi_version = 0;
    int detected_memory64 = 0;
    uint64_t probe_linear = 0;
    {
        /* The probe's deadline is the default compute timeout, clamped to
         * what is left of the run that loads the module: modules load lazily
         * at the first compute.call, so a start function ran up to the full
         * default past the run's deadline (request_ms) on the event loop
         * (convergence phase 2, L2). Nothing left: refuse as timed out. */
        const uint64_t probe_full = hl_wasm_timeout_resolve(0);
        const uint64_t probe_ms = hl_run_deadline_clamp_ms(probe_full);
        if (probe_ms == 0) {
            if (adopted) {
                preload_release(cache, name, PRELOAD_PUT_BACK, NULL);
                return HL_WASM_ERR_TIMEOUT;
            }
            wasm_runtime_unload(module);
            free(buf);
            return HL_WASM_ERR_TIMEOUT;
        }
        const int probe_clamped = probe_ms < probe_full;
        HlWasmWatch watch = {0};
        if (hl_wasm_watch_arm(&watch, (uint32_t)probe_ms, NULL) != 0) {
            if (adopted) {
                preload_release(cache, name, PRELOAD_PUT_BACK, NULL);
                return HL_WASM_ERR_INTERNAL;
            }
            wasm_runtime_unload(module);
            free(buf);
            return HL_WASM_ERR_INTERNAL;
        }
        error_buf[0] = '\0';
        HlWasmLogQuota lq = log_quota_open();   /* start functions (audit 41) */
        wasm_module_inst_t tmp_inst = hl_wasm_watch_instantiate(
            &watch, module, 8192, 8192, error_buf, sizeof(error_buf));
        log_quota_close(lq);
        if (tmp_inst) {
            /* The pool bound (pool_linear_bound) starts from this: initial
             * memory, the start function and a fixed 8 KiB heap - measured
             * before hull_version runs, so no call can widen it. A module
             * with no memory measures 0 and is given one page so it still
             * pools (audit 29). */
            probe_linear = linear_memory_bytes(tmp_inst);
            if (!probe_linear) probe_linear = HL_WASM_PAGE_BYTES;
            wasm_function_inst_t ver_fn = wasm_runtime_lookup_function(
                tmp_inst, "hull_version");
            if (ver_fn) {
                wasm_exec_env_t env = wasm_runtime_create_exec_env(tmp_inst, 8192);
                if (env) {
                    /* Metered like any call: a hull_version that loops hung
                     * whatever loaded the module (the event loop). */
                    wasm_runtime_set_instruction_count_limit(env, HL_WASM_DEFAULT_GAS);
                    uint32_t argv[1] = {0};
                    hl_wasm_watch_bind(&watch, tmp_inst);
                    HlWasmLogQuota vq = log_quota_open();   /* audit 41 */
                    if (wasm_runtime_call_wasm(env, ver_fn, 0, argv))
                        abi_version = argv[0];
                    log_quota_close(vq);
                    hl_wasm_watch_bind(&watch, NULL);
                    wasm_runtime_destroy_exec_env(env);
                }
            }
            /* Detect Memory64 through the public accessor (patch 0005): no
             * WAMR-internal header, no config-macro coupling. Returns false for a
             * wasm32 module or a NULL memory. */
            wasm_memory_inst_t mem = wasm_runtime_get_default_memory(tmp_inst);
            if (wasm_runtime_memory_is_memory64(mem))
                detected_memory64 = 1;
            wasm_runtime_deinstantiate(tmp_inst);
        }
        hl_wasm_watch_disarm(&watch);
        /* Stopped by the run's deadline, not the compute timeout: the module
         * may be fine, the run is out of time. Not cached; the next run
         * loads it again. */
        if (!tmp_inst && probe_clamped && wasm_is_timeout_exception(error_buf)) {
            log_warn("[wasm] module '%s': loading it ran past the run's "
                     "deadline", name);
            if (adopted) {
                preload_release(cache, name, PRELOAD_PUT_BACK, NULL);
                return HL_WASM_ERR_TIMEOUT;
            }
            wasm_runtime_unload(module);
            free(buf);
            return HL_WASM_ERR_TIMEOUT;
        }
        /* A start function that runs past the deadline would do so again at
         * every instantiation: refuse the module outright. */
        if (!tmp_inst && wasm_is_timeout_exception(error_buf)) {
            log_error("[wasm] module '%s': its start function did not finish "
                      "within the compute timeout", name);
            if (adopted)
                preload_release(cache, name, PRELOAD_REFUSE,
                                "its start function did not finish within "
                                "the compute timeout");
            wasm_runtime_unload(module);
            free(buf);
            return HL_WASM_ERR_LOAD;
        }
    }

    /* TS-2: Mutex-protect cache insertion to prevent concurrent duplicate loads */
    pthread_mutex_lock(&cache->pool_mutex);

    /* Double-check: another thread may have loaded this module while we were
     * doing the (unlocked) wasm_runtime_load + ABI probe above. */
    if (cache_find(cache, name)) {
        pthread_mutex_unlock(&cache->pool_mutex);
        /* WAMR ownership: wasm_runtime_load borrows buf; wasm_runtime_unload
         * releases the module but does NOT free buf - caller retains ownership.
         * Both unload and free are required here. */
        if (adopted) preload_release(cache, name, PRELOAD_ADOPTED, NULL);
        wasm_runtime_unload(module);
        free(buf);
        return 0;
    }

    if (cache->count >= HL_WASM_CACHE_MAX) {
        pthread_mutex_unlock(&cache->pool_mutex);
        log_error("[wasm] module cache full (max %d)", HL_WASM_CACHE_MAX);
        if (adopted)
            preload_release(cache, name, PRELOAD_REFUSE, "module cache full");
        wasm_runtime_unload(module);
        free(buf);
        return HL_WASM_ERR_INTERNAL;
    }

    /* Add to cache */
    HlWasmModule *cached = &cache->modules[cache->count];
    snprintf(cached->name, sizeof(cached->name), "%s", name);
    cached->module = module;
    cached->wasm_buf = buf;
    cached->wasm_buf_len = buf_len;
    cached->is_aot = is_aot;
    cached->is_memory64 = detected_memory64;
    cached->abi_version = abi_version;
    cached->probe_linear_bytes = probe_linear;
    if (pthread_mutex_init(&cached->mutex, NULL) != 0) {
        pthread_mutex_unlock(&cache->pool_mutex);
        log_error("[wasm] per-module mutex init failed for '%s'", name);
        if (adopted)
            preload_release(cache, name, PRELOAD_REFUSE,
                            "per-module mutex init failed");
        wasm_runtime_unload(module);
        free(buf);
        return HL_WASM_ERR_INTERNAL;
    }
    cache->count++;

    pthread_mutex_unlock(&cache->pool_mutex);
    if (adopted)
        preload_release(cache, name, PRELOAD_ADOPTED, NULL);   /* cache owns it */

    log_info("[wasm] cached module '%s' (abi=%u, aot=%d, mem64=%d)",
             name, cached->abi_version, is_aot, detected_memory64);

    /* AOT-fallback warning: Hull always links the WAMR AOT loader, so
     * loading via the (much slower) fast interpreter when an AOT-compiled
     * variant could exist is almost always a build-pipeline oversight.
     * Fires once per module load (which is cached, so once per process).
     *
     * Suppress the warning when HULL_QUIET_AOT=1 (set by tests + CI that
     * intentionally exercise the interpreter path). */
    if (!is_aot && disk_ok) {
        /* Development: AOT is never read from disk, so this is expected. */
        log_debug("[wasm] module '%s' runs in the fast interpreter in "
                  "development; `hull build` compiles it to AOT", name);
    } else if (!is_aot && !aot_refused && getenv("HULL_QUIET_AOT") == NULL) {
        log_warn("[wasm] module '%s' is running in the fast interpreter "
                 "(no AOT artifact found). Compile with `wamrc` (make wamrc) "
                 "and rebuild - AOT is typically ~50x faster.",
                 name);
    }
    return 0;
}

/* Malformed per-invocation span request: `spans` and `span_count` must agree
 * (spans != NULL iff span_count > 0, and span_count >= 0). Scripts cannot
 * construct this -- the bindings set both or neither (mapped-spans item C) -- but
 * a C embedder could, so the C consumption path (item D) fails closed on it
 * before any module lookup, buffer borrow, or instance acquisition. Returns 1 if
 * malformed, 0 otherwise (and 0 for a NULL opts). */
static int spans_req_malformed(const HlWasmCallOpts *opts)
{
    if (!opts)
        return 0;
    if (opts->span_count < 0)
        return 1;
    if (opts->spans && opts->span_count <= 0)
        return 1;
    if (!opts->spans && opts->span_count > 0)
        return 1;
    return 0;
}

/* ── Call module (thin wrapper over call_buf) ──────────────────────── */

int hl_cap_wasm_call(HlWasmCache *cache, const char *name,
                     const void *input, size_t input_len,
                     void **output, size_t *output_len,
                     const HlWasmCallOpts *opts,
                     HlWasmCallbackFn callback_fn, void *callback_ctx,
                     const struct HlVfs *app_vfs, const char *app_dir,
                     HlAllocator *alloc, const char **err_msg)
{
    if (!output || !output_len) {
        if (err_msg) *err_msg = "internal_error";
        return HL_WASM_ERR_INTERNAL;
    }
    *output = NULL;
    *output_len = 0;

    HlWasmBuffer *buf = NULL;
    int rc = hl_cap_wasm_call_buf(cache, name, input, input_len,
                                   &buf, opts, callback_fn, callback_ctx,
                                   app_vfs, app_dir, alloc, err_msg);
    if (rc != HL_WASM_OK)
        return rc;

    if (buf) {
        size_t buf_len = hl_wasm_buffer_len(buf);
        if (buf_len > 0) {
            *output = hl_wasm_buffer_materialize(buf, output_len, alloc);
            hl_wasm_buffer_destroy(buf);
            hl_alloc_free(alloc, buf, sizeof(*buf));
            if (!*output) {
                if (err_msg) *err_msg = "internal_error";
                return HL_WASM_ERR_INTERNAL;
            }
        } else {
            hl_wasm_buffer_destroy(buf);
            hl_alloc_free(alloc, buf, sizeof(*buf));
        }
    }
    return HL_WASM_OK;
}

/* ── Call module (buffer output) ───────────────────────────────────── */

static const char *const err_timeout = "timeout";

/* The wall-clock bound of a call made from a run (audit convergence §6.2):
 * the call's own timeout (@p requested, 0 = the default, clamped to the
 * maximum) and no later than the calling run's deadline. A synchronous
 * compute.call / instance:call / compute.instance() holds the run - and the
 * event loop - for its whole length, and the run watchdog's flag is not seen
 * while guest code runs, so the guest's 10 s default (up to 1 h) outlived a
 * request_ms of 1.5 s. A pool thread (compute.async) is in no run, so its
 * calls keep their own timeout: they hold no loop. -1 = the run's deadline
 * has passed (refuse as a timeout, run nothing). */
static int wasm_run_timeout(uint32_t requested, uint32_t *out)
{
    uint64_t ms = hl_run_deadline_clamp_ms(hl_wasm_timeout_resolve(requested));
    if (ms == 0) return -1;
    *out = (uint32_t)ms;
    return 0;
}

/* Bytes of the instance's default linear memory right now: its initial
 * memory, the app heap WAMR inserted and whatever memory.grow added. */
static uint64_t linear_memory_bytes(wasm_module_inst_t inst)
{
    wasm_memory_inst_t mem = wasm_runtime_get_default_memory(inst);
    return mem ? (uint64_t)wasm_memory_get_cur_page_count(mem) *
                 (uint64_t)wasm_memory_get_bytes_per_page(mem)
               : 0;
}

/* Whether [app, app + len) lies inside the instance's default linear memory
 * as it is now. Pure arithmetic - unlike wasm_runtime_validate_app_addr it
 * sets no exception and does not accept the shared heaps (segments, mapped
 * spans) above linear memory. The buffers Hull allocates with
 * wasm_runtime_module_malloc and the output the guest reports writing are
 * checked with it before the host copies into or out of them (audit 23):
 * when the module supplies its own allocator WAMR returns memory_data +
 * whatever offset the guest's malloc handed back, unchecked, and
 * addr_app_to_native checks only the first byte. hl_cap_wasm_load refuses
 * such modules; this is the second line. */
static int range_in_linear_memory(wasm_module_inst_t inst, uint64_t app,
                                  uint64_t len)
{
    uint64_t lin = linear_memory_bytes(inst);
    return app <= lin && len <= lin - app;
}

/* The call, under @p watch (armed by hl_cap_wasm_call_buf, unbound): bound to
 * the instance during instantiation and during the hull_process call only. */
static int call_buf_impl(HlWasmCache *cache, const char *name,
                         const void *input, size_t input_len,
                         HlWasmBuffer **output_buf,
                         const HlWasmCallOpts *opts,
                         HlWasmCallbackFn callback_fn, void *callback_ctx,
                         const struct HlVfs *app_vfs, const char *app_dir,
                         HlAllocator *alloc, const char **err_msg,
                         HlWasmWatch *watch)
{
    static const char *err_internal  = "internal_error";
    static const char *err_not_found = "not_found";
    static const char *err_gas       = "gas_exhausted";
    static const char *err_output    = "output_too_small";
    static const char *err_input     = "input_too_large";
    static const char *err_load      = "load_failed";
    static const char *err_no_export = "no_hull_process_export";
    static const char *err_call      = "call_failed";

    if (!cache || !cache->initialized || !name || !output_buf) {
        if (err_msg) *err_msg = err_internal;
        return HL_WASM_ERR_INTERNAL;
    }

    /* Malformed span request: reject BEFORE module lookup / buffer borrow /
     * instance acquisition, fail closed with no state change (item D). */
    if (spans_req_malformed(opts)) {
        *output_buf = NULL;
        if (err_msg) *err_msg = "bad_spans";
        return HL_WASM_ERR_INTERNAL;
    }

    if (validate_module_name(name) != 0) {
        if (err_msg) *err_msg = err_not_found;
        return HL_WASM_ERR_NOT_FOUND;
    }

    *output_buf = NULL;

    /* Apply defaults */
    uint64_t max_input  = opts && opts->max_input  ? opts->max_input  : HL_WASM_DEFAULT_MAX_INPUT;
    uint64_t max_output = opts && opts->max_output  ? opts->max_output : HL_WASM_DEFAULT_MAX_OUTPUT;
    uint32_t heap_size  = opts && opts->heap_size   ? opts->heap_size  : HL_WASM_DEFAULT_HEAP;
    uint32_t stack_size = opts && opts->stack_size   ? opts->stack_size : HL_WASM_DEFAULT_STACK;
    int64_t  gas        = opts && opts->gas          ? opts->gas        : HL_WASM_DEFAULT_GAS;
    /* A non-positive gas is "the default", never "unmetered": a limit is
     * set only for gas > 0, so {gas = -1} ran an infinite loop forever. */
    if (gas <= 0) gas = HL_WASM_DEFAULT_GAS;

    /* Clamp to maximums (I/O limits widened for Memory64 after module detection) */
    if (max_input > HL_WASM64_MAX_IO_SIZE)   max_input = HL_WASM64_MAX_IO_SIZE;
    if (max_output > HL_WASM64_MAX_IO_SIZE)  max_output = HL_WASM64_MAX_IO_SIZE;
    if (heap_size > (uint32_t)HL_WASM_MAX_HEAP) heap_size = (uint32_t)HL_WASM_MAX_HEAP;
    if (stack_size > (uint32_t)HL_WASM_MAX_STACK) stack_size = (uint32_t)HL_WASM_MAX_STACK;
    if (gas > HL_WASM_MAX_GAS)             gas = HL_WASM_MAX_GAS;

    /* Validate input size */
    if (input_len > max_input) {
        if (err_msg) *err_msg = err_input;
        return HL_WASM_ERR_INPUT;
    }

    /* Audit log */
    if (hl_audit_enabled) {
        ShJsonWriter w = hl_audit_begin("compute.call_buf");
        sh_json_write_kv_string(&w, "module", name);
        hl_audit_end(&w);
    }

    /* Lazy-load module.  The initial cache_find is under pool_mutex to
     * prevent torn reads if another thread is concurrently in
     * hl_cap_wasm_load (which writes cache entries under the same lock). */
    HlWasmModule *mod = NULL;
    {
        pthread_mutex_lock(&cache->pool_mutex);
        mod = cache_find(cache, name);
        pthread_mutex_unlock(&cache->pool_mutex);
    }
    if (!mod) {
        int rc = hl_cap_wasm_load(cache, name, app_vfs, app_dir);
        if (rc != 0) {
            if (err_msg) *err_msg = rc == HL_WASM_ERR_NOT_FOUND ? err_not_found
                                  : rc == HL_WASM_ERR_TIMEOUT   ? err_timeout
                                                                : err_load;
            return rc;
        }
        pthread_mutex_lock(&cache->pool_mutex);
        mod = cache_find(cache, name);
        pthread_mutex_unlock(&cache->pool_mutex);
        if (!mod) {
            if (err_msg) *err_msg = err_internal;
            return HL_WASM_ERR_INTERNAL;
        }
    }

    /* Memory64 modules require AOT (fast interpreter doesn't support Memory64) */
    if (mod->is_memory64 && !mod->is_aot) {
        if (err_msg) *err_msg = "memory64_requires_aot";
        return HL_WASM_ERR_LOAD;
    }

    /* Tighten I/O clamp for WASM32 modules */
    if (!mod->is_memory64) {
        if (max_input > HL_WASM_MAX_IO_SIZE)   max_input = HL_WASM_MAX_IO_SIZE;  // NOLINT
        if (max_output > HL_WASM_MAX_IO_SIZE)  max_output = HL_WASM_MAX_IO_SIZE;
    }
    (void)max_input; /* used only for validation at line 614; narrowing preserved for consistency */

    /* D1 (mapped-spans): a per-invocation spans call is mutually exclusive with
     * module segments (compute.segment) for cut 1 -- WAMR attaches one shared-heap
     * chain per instance. Decide under mod->mutex (the same lock compute.segment
     * mutates shared_data under) BEFORE instance acquisition / span borrow / heap
     * creation, so the decision cannot race a concurrent segment mutation and a
     * rejection leaves the pool / borrows / heaps untouched. */
    int have_spans = (opts && opts->spans && opts->span_count > 0);
    if (have_spans) {
        pthread_mutex_lock(&mod->mutex);
        int has_segments = (mod->shared_data != NULL);
        pthread_mutex_unlock(&mod->mutex);
        if (has_segments) {
            if (err_msg) *err_msg = "spans_with_segments";
            return HL_WASM_ERR_INTERNAL;
        }
    }

    /* Try to acquire from instance pool.
     * Shared data is snapshotted under the mutex for thread safety. */
    wasm_module_inst_t inst = NULL;
    wasm_exec_env_t exec_env = NULL;
    wasm_function_inst_t process_fn = NULL;
    const HlWasmSharedData *sd_snapshot = NULL;
    HlWasmChainRef chain = { 0, 0 };
    int from_pool = pool_acquire(mod, heap_size, stack_size,
                                 &inst, &exec_env, &process_fn,
                                 &chain, &sd_snapshot);

    if (!from_pool) {
        char error_buf[256];
        error_buf[0] = '\0';
        /* The instance's own start / ctor functions run here, under the
         * call's watch (they are not metered by gas). */
        HlWasmLogQuota lq = log_quota_open();   /* start functions (audit 41) */
        inst = hl_wasm_watch_instantiate(
            watch, mod->module, stack_size, heap_size,
            error_buf, sizeof(error_buf));
        log_quota_close(lq);
        if (!inst) {
            log_error("[wasm] instantiate '%s' failed: %s", name, error_buf);
            if (wasm_is_timeout_exception(error_buf)) {
                if (err_msg) *err_msg = err_timeout;
                return HL_WASM_ERR_TIMEOUT;
            }
            if (err_msg) *err_msg = err_internal;
            return HL_WASM_ERR_INTERNAL;
        }

        process_fn = wasm_runtime_lookup_function(inst, "hull_process");
        if (!process_fn) {
            log_error("[wasm] module '%s' missing hull_process export", name);
            if (err_msg) *err_msg = err_no_export;
            wasm_runtime_deinstantiate(inst);
            return HL_WASM_ERR_NOT_FOUND;
        }

        exec_env = wasm_runtime_create_exec_env(inst, stack_size);
        if (!exec_env) {
            log_error("[wasm] failed to create exec env for '%s'", name);
            if (err_msg) *err_msg = err_internal;
            wasm_runtime_deinstantiate(inst);
            return HL_WASM_ERR_INTERNAL;
        }
    }

    /* Attach the module's segment chain to a NEW instance, reading it under
     * mod->mutex (the lock segment changes take) and counting the attach. A
     * pooled instance already carries the current chain: pool_acquire only
     * hands out one whose generation is current, and WAMR refuses a second
     * attach. For a spans call the segment chain is NOT attached (D1
     * guaranteed no segments at decision time; a raced-in segment set applies
     * to future calls, never this one) -- only the span chain is attached
     * below, preserving WAMR's one-chain-per-instance rule; the instance then
     * carries no module chain and is not pooled while segments exist. A failed
     * attach destroys the instance (success=0). */
    if (!from_pool) {
        const char *attach_err = NULL;
        pthread_mutex_lock(&mod->mutex);
        int arc = 0;
        if (have_spans) {
            chain.gen = mod->chain_gen;
            chain.attached = 0;
        } else {
            arc = chain_attach_locked(mod, inst, &chain, &attach_err);
            sd_snapshot = mod->shared_data;
        }
        pthread_mutex_unlock(&mod->mutex);
        if (arc != 0) {
            if (err_msg) *err_msg = attach_err;
            hl_wasm_pool_release(cache, mod, inst, exec_env, process_fn,
                                 heap_size, stack_size, 0, chain);
            return HL_WASM_ERR_INTERNAL;
        }
    }
    /* DATA_INFO describes the module chain; a spans call has none attached. */
    if (have_spans)
        sd_snapshot = NULL;

    /* Build + attach the per-invocation span set on the executing thread, AFTER
     * instance acquisition. On any add/attach failure, roll the partial set back
     * (teardown), release the instance, and return -- no heap/borrow left behind. */
    HlWasmSpanSet span_set;
    int spans_active = 0;
    if (have_spans) {
        hl_wasm_span_set_init(&span_set, mod->is_memory64);
        const char *span_err = NULL;
        int failed = 0;
        for (int i = 0; i < opts->span_count && !failed; i++) {
            if (hl_wasm_span_set_add(&span_set, opts->spans[i].buf,
                                     opts->spans[i].name, &span_err) != 0)
                failed = 1;
        }
        if (!failed && hl_wasm_span_set_attach(&span_set, inst, &span_err) != 0)
            failed = 1;
        if (failed) {
            span_set_finish(cache, &span_set);
            if (err_msg) *err_msg = span_err ? span_err : "span_attach_failed";
            hl_wasm_pool_release(cache, mod, inst, exec_env, process_fn,
                                 heap_size, stack_size, 0, chain);
            return HL_WASM_ERR_INTERNAL;
        }
        spans_active = 1;
    }

    int ret = HL_WASM_ERR_INTERNAL;

    /* Set instruction count limit (gas metering) */
    if (gas > 0) {
        if (gas > INT_MAX)
            log_warn("[wasm] gas %" PRId64 " exceeds INT_MAX, clamped", gas);
        int gas_int = (gas > INT_MAX) ? INT_MAX : (int)gas;
        wasm_runtime_set_instruction_count_limit(exec_env, gas_int);
    }

    /* Allocate input buffer in WASM linear memory */
    void *native_in = NULL;
    uint64_t wasm_in_ptr = 0;
    if (input_len > 0) {
        wasm_in_ptr = wasm_runtime_module_malloc(inst, (uint64_t)input_len, &native_in);
        if (!wasm_in_ptr || !native_in ||
            !range_in_linear_memory(inst, wasm_in_ptr, (uint64_t)input_len)) {
            log_error("[wasm] failed to allocate input buffer (%zu bytes)", input_len);
            if (err_msg) *err_msg = err_internal;
            if (spans_active) span_set_finish(cache, &span_set);
            hl_wasm_pool_release(cache, mod, inst, exec_env, process_fn,
                         heap_size, stack_size, 0, chain);
            return HL_WASM_ERR_INTERNAL;
        }
        memcpy(native_in, input, input_len);
    }

    /* Allocate output buffer in WASM linear memory */
    void *native_out = NULL;
    uint64_t wasm_out_ptr = 0;
    if (max_output > 0) {
        wasm_out_ptr = wasm_runtime_module_malloc(inst, (uint64_t)max_output, &native_out);
        if (!wasm_out_ptr || !native_out ||
            !range_in_linear_memory(inst, wasm_out_ptr, max_output)) {
            log_error("[wasm] failed to allocate output buffer (%" PRIu64 " bytes)", max_output);
            if (err_msg) *err_msg = err_internal;
            if (wasm_in_ptr) wasm_runtime_module_free(inst, wasm_in_ptr);
            if (spans_active) span_set_finish(cache, &span_set);
            hl_wasm_pool_release(cache, mod, inst, exec_env, process_fn,
                         heap_size, stack_size, 0, chain);
            return HL_WASM_ERR_INTERNAL;
        }
    }

    /* Save and set thread-local callback context (reentry-safe) */
    HlHostCallCtx saved_ctx = tl_host_ctx;
    (void)log_quota_open();   /* the call's own quota (audit 41) */
    tl_host_ctx.fn = callback_fn;
    tl_host_ctx.ctx = callback_ctx;
    tl_host_ctx.shared_data = sd_snapshot;
    tl_host_ctx.spans = spans_active ? &span_set : NULL;

    /* Call hull_process with the appropriate ABI.
     * WASM32: hull_process(i32, i32, i32, i32) -> i32 = 4 argv cells
     * Memory64: hull_process(i64, i64, i64, i64) -> i32 = 8 argv cells (2 per i64) */
    uint32_t argv[9]; /* max 8 cells + 1 for result */
    int argc;
    if (mod->is_memory64) {
        argv[0] = (uint32_t)(wasm_in_ptr);        argv[1] = (uint32_t)(wasm_in_ptr >> 32);
        argv[2] = (uint32_t)(input_len);           argv[3] = (uint32_t)((uint64_t)input_len >> 32);
        argv[4] = (uint32_t)(wasm_out_ptr);        argv[5] = (uint32_t)(wasm_out_ptr >> 32);
        argv[6] = (uint32_t)(max_output);          argv[7] = (uint32_t)(max_output >> 32);
        argc = 8;
    } else {
        /* WASM32: addresses guaranteed ≤ UINT32_MAX by module_malloc */
        if (wasm_in_ptr > UINT32_MAX || wasm_out_ptr > UINT32_MAX) {
            if (err_msg) *err_msg = err_internal;
            goto cleanup_bufs_err;
        }
        argv[0] = (uint32_t)wasm_in_ptr;
        argv[1] = (uint32_t)input_len;
        argv[2] = (uint32_t)wasm_out_ptr;
        argv[3] = (uint32_t)max_output;
        argc = 4;
    }

    /* The watch covers the call itself: bound to the instance only while
     * guest code runs, so the watchdog can never touch the instance after it
     * goes back to the pool or is destroyed. */
    /* Guest time is the run's work (audit convergence §6.2): NOT excluded
     * from the binding dispatcher's measured charge (shared/dispatch_meter.h).
     * Gas meters interpreted code only - WAMR meters no AOT code, which a
     * production `hull build` with wamrc runs - so a guest call was free to
     * the budget. A call on a pool thread (compute.async) is in no binding
     * call and charges nothing: it holds no loop. */
    hl_wasm_watch_bind(watch, inst);
    int call_ok = wasm_runtime_call_wasm(exec_env, process_fn,
                                         (uint32_t)argc, argv);
    hl_wasm_watch_bind(watch, NULL);
    if (!call_ok) {
        const char *exception = wasm_runtime_get_exception(inst);
        if (wasm_is_gas_exception(exception)) {
            log_warn("[wasm] gas exhausted for '%s'", name);
            if (err_msg) *err_msg = err_gas;
            ret = HL_WASM_ERR_GAS;
        } else if (wasm_is_timeout_exception(exception)) {
            log_warn("[wasm] '%s' stopped by the compute timeout", name);
            if (err_msg) *err_msg = err_timeout;
            ret = HL_WASM_ERR_TIMEOUT;
        } else {
            log_error("[wasm] call '%s' failed: %s", name,
                      exception ? exception : "unknown");
            if (err_msg) *err_msg = err_call;
        }
        goto cleanup_bufs_err;
    }

    /* Get return value (bytes written or error code) */
    int32_t result = (int32_t)argv[0];

    if (result < 0) {
        if (result == -2) {
            if (err_msg) *err_msg = err_output;
            ret = HL_WASM_ERR_OUTPUT;
        } else {
            if (err_msg) *err_msg = err_call;
            ret = HL_WASM_ERR_INTERNAL;
        }
        goto cleanup_bufs_err;
    }

    /* A memory.grow during the call may have moved linear memory (WAMR
     * reallocates it where no guard region is reserved): take the output's
     * native address again. */
    if (wasm_out_ptr) {
        native_out = wasm_runtime_addr_app_to_native(inst, wasm_out_ptr);
        if (!native_out) {
            if (err_msg) *err_msg = err_internal;
            goto cleanup_bufs_err;
        }
    }

    /* A guest that reports more bytes than the output buffer it was given
     * holds is an output error, not an empty success (audit 18). */
    if ((uint64_t)result > max_output) {
        if (err_msg) *err_msg = err_output;
        ret = HL_WASM_ERR_OUTPUT;
        goto cleanup_bufs_err;
    }

    /* The bytes the host is about to read (or hand out zero-copy) must lie in
     * linear memory as it is after the call - addr_app_to_native above
     * checked only the first one (audit 23). */
    if (wasm_out_ptr &&
        !range_in_linear_memory(inst, wasm_out_ptr, (uint64_t)result)) {
        if (err_msg) *err_msg = err_internal;
        goto cleanup_bufs_err;
    }

    /* An async op's output is taken on its VM's in-flight result total
     * before the host copies it off the heap (audit 29). */
    if (result > 0 && opts &&
        hl_offheap_shared_take(opts->result_hold, (size_t)result) != 0) {
        if (err_msg) *err_msg = "result too large";
        ret = HL_WASM_ERR_OUTPUT;
        goto cleanup_bufs_err;
    }

    /* Free input allocation - no longer needed */
    host_ctx_restore(&saved_ctx);   /* restores (clears) tl_host_ctx.spans before teardown */
    if (wasm_in_ptr) wasm_runtime_module_free(inst, wasm_in_ptr);

    /* Spans back the INPUT (now consumed by the call): tear the set down HERE,
     * before creating the output buffer (which may keep the instance checked out
     * on the zero-copy path) or releasing the instance -- teardown precedes any
     * ownership transfer or pool release. Covers the zero-copy, copied, and
     * zero-length output paths that all follow. */
    if (spans_active) span_set_finish(cache, &span_set); /* terminal: no re-read */

    /* Create output buffer */
    if (result > 0) {
        int poolable = (heap_size <= HL_WASM_POOL_HEAP_THRESHOLD);
        /* A zero-copy buffer keeps the instance - its linear memory, app
         * heap and exec-env stack, none of it on the VM heap - checked out
         * until the buffer is closed or collected. It counts as a live
         * instance (audit 12): past the cache's live count / bytes the output
         * is copied instead and the instance goes straight back. The
         * reservation is released in hl_wasm_buffer_destroy. It is the
         * linear memory the instance holds NOW, plus its stack (audit 15
         * follow-up): the call may have grown it with memory.grow far past
         * heap_size, and no guest code runs on it while it is checked out. */
        uint64_t zc_bytes = linear_memory_bytes(inst) + (uint64_t)stack_size;
        if (poolable && hl_wasm_live_instance_reserve(cache, zc_bytes) == 0) {
            /* Zero-copy: wrap WASM linear memory, keep instance checked out */
            *output_buf = hl_wasm_buffer_create_wasm(
                inst, exec_env, process_fn, mod, cache,
                wasm_out_ptr, native_out, (size_t)result,
                heap_size, stack_size, chain.gen, chain.attached,
                zc_bytes, alloc);
            if (*output_buf)
                return HL_WASM_OK; /* instance stays checked out */
            hl_wasm_live_instance_release(cache, zc_bytes);
            /* RL-1: When hl_wasm_buffer_create_wasm fails, we fall through to the
             * non-poolable path which properly frees wasm_out_ptr and releases
             * the instance via hl_wasm_pool_release below. */
        }
        /* Non-poolable or alloc failure: copy output, release instance */
        *output_buf = hl_wasm_buffer_create_owned(native_out, (size_t)result, alloc);
    } else {
        /* Zero-length output */
        *output_buf = hl_wasm_buffer_create_owned(NULL, 0, alloc);
    }

    if (wasm_out_ptr) wasm_runtime_module_free(inst, wasm_out_ptr);
    int ok = (*output_buf != NULL);
    hl_wasm_pool_release(cache, mod, inst, exec_env, process_fn,
                 heap_size, stack_size, ok, chain);

    return ok ? HL_WASM_OK : HL_WASM_ERR_INTERNAL;

cleanup_bufs_err:
    host_ctx_restore(&saved_ctx);   /* restores (clears) tl_host_ctx.spans before teardown */
    if (spans_active) span_set_finish(cache, &span_set); /* terminal: no re-read */
    if (wasm_in_ptr)  wasm_runtime_module_free(inst, wasm_in_ptr);
    if (wasm_out_ptr) wasm_runtime_module_free(inst, wasm_out_ptr);
    hl_wasm_pool_release(cache, mod, inst, exec_env, process_fn,
                 heap_size, stack_size, 0, chain);
    return ret;
}

int hl_cap_wasm_call_buf(HlWasmCache *cache, const char *name,
                         const void *input, size_t input_len,
                         HlWasmBuffer **output_buf,
                         const HlWasmCallOpts *opts,
                         HlWasmCallbackFn callback_fn, void *callback_ctx,
                         const struct HlVfs *app_vfs, const char *app_dir,
                         HlAllocator *alloc, const char **err_msg)
{
    /* Gas bounds interpreted code only; this wall-clock watch bounds the
     * whole call - AOT code and the instance's start / ctor functions too. */
    uint32_t timeout_ms;
    if (wasm_run_timeout(opts ? opts->timeout_ms : 0, &timeout_ms) != 0) {
        if (output_buf) *output_buf = NULL;
        if (err_msg) *err_msg = err_timeout;
        return HL_WASM_ERR_TIMEOUT;
    }
    HlWasmWatch watch = {0};
    if (hl_wasm_watch_arm(&watch, timeout_ms, NULL) != 0) {
        if (output_buf) *output_buf = NULL;
        if (err_msg) *err_msg = "watchdog_unavailable";
        return HL_WASM_ERR_INTERNAL;
    }
    int rc = call_buf_impl(cache, name, input, input_len, output_buf, opts,
                           callback_fn, callback_ctx, app_vfs, app_dir,
                           alloc, err_msg, &watch);
    hl_wasm_watch_disarm(&watch);
    return rc;
}

/* ── Persistent instance: create ───────────────────────────────────── */

/* Live persistent-instance accounting (audit 10, HL_WASM_MAX_LIVE_*). The
 * byte budget never refuses the first instance. */
int hl_wasm_live_instance_reserve(HlWasmCache *cache, uint64_t bytes)
{
    int max = cache->max_live_instances > 0 ? cache->max_live_instances
                                            : HL_WASM_MAX_LIVE_INSTANCES;
    int rc = 0;
    pthread_mutex_lock(&cache->pool_mutex);
    if (cache->live_instances >= max ||
        (cache->live_instances > 0 &&
         (bytes > HL_WASM_MAX_LIVE_INSTANCE_BYTES ||
          cache->live_instance_bytes > HL_WASM_MAX_LIVE_INSTANCE_BYTES - bytes))) {
        rc = -1;
    } else {
        cache->live_instances++;
        cache->live_instance_bytes += bytes;
    }
    pthread_mutex_unlock(&cache->pool_mutex);
    return rc;
}

void hl_wasm_live_instance_release(HlWasmCache *cache, uint64_t bytes)
{
    pthread_mutex_lock(&cache->pool_mutex);
    if (cache->live_instances > 0) cache->live_instances--;
    cache->live_instance_bytes = cache->live_instance_bytes >= bytes
                                     ? cache->live_instance_bytes - bytes : 0;
    pthread_mutex_unlock(&cache->pool_mutex);
}

/* The max_memory_pages a persistent instance is instantiated with (audit 15
 * follow-up): its default memory's declared initial pages plus
 * hl_wasm_grow_pages(heap_size), never above the declared maximum. WAMR adds
 * the app heap it inserts to both the initial and the maximum page count, so
 * the instance can grow by exactly that many pages past where it starts,
 * with or without an app heap (a module exporting malloc / free gets none).
 * The memory is found through the public import / export listing (an
 * imported memory is index 0); one the module neither imports nor exports
 * gets 1, which WAMR raises to its initial size - no growth at all. */
static uint32_t persistent_max_pages(wasm_module_t module, uint32_t heap_size)
{
    wasm_memory_type_t mt = NULL;
    int32_t n = wasm_runtime_get_import_count(module);
    for (int32_t i = 0; i < n && !mt; i++) {
        wasm_import_t it;
        memset(&it, 0, sizeof(it));
        wasm_runtime_get_import_type(module, i, &it);
        if (it.kind == WASM_IMPORT_EXPORT_KIND_MEMORY)
            mt = it.u.memory_type;
    }
    n = wasm_runtime_get_export_count(module);
    for (int32_t i = 0; i < n && !mt; i++) {
        wasm_export_t et;
        memset(&et, 0, sizeof(et));
        wasm_runtime_get_export_type(module, i, &et);
        if (et.kind == WASM_IMPORT_EXPORT_KIND_MEMORY)
            mt = et.u.memory_type;
    }
    if (!mt)
        return 1;
    uint64_t want = (uint64_t)wasm_memory_type_get_init_page_count(mt) +
                    hl_wasm_grow_pages(heap_size);
    uint64_t declared_max = wasm_memory_type_get_max_page_count(mt);
    if (want > declared_max) want = declared_max;
    if (want == 0) want = 1;    /* 0 would mean "the module's maximum" */
    return want > UINT32_MAX ? UINT32_MAX : (uint32_t)want;
}

HlWasmInstance *hl_cap_wasm_instance_create(HlWasmCache *cache,
                                             const char *name,
                                             const HlWasmCallOpts *opts,
                                             const struct HlVfs *app_vfs,
                                             const char *app_dir,
                                             HlAllocator *alloc,
                                             const char **err_msg)
{
    static const char *err_internal  = "internal_error";
    static const char *err_not_found = "not_found";
    static const char *err_load      = "load_failed";
    static const char *err_no_export = "no_hull_process_export";

    if (!cache || !cache->initialized || !name) {
        if (err_msg) *err_msg = err_internal;
        return NULL;
    }
    if (validate_module_name(name) != 0) {
        if (err_msg) *err_msg = err_not_found;
        return NULL;
    }

    /* Apply defaults */
    uint32_t heap_size  = opts && opts->heap_size  ? opts->heap_size  : HL_WASM_DEFAULT_HEAP;
    uint32_t stack_size = opts && opts->stack_size  ? opts->stack_size : HL_WASM_DEFAULT_STACK;

    /* Clamp to maximums */
    if (heap_size > (uint32_t)HL_WASM_MAX_HEAP)  heap_size = (uint32_t)HL_WASM_MAX_HEAP;
    if (stack_size > (uint32_t)HL_WASM_MAX_STACK) stack_size = (uint32_t)HL_WASM_MAX_STACK;

    /* Lazy-load module */
    HlWasmModule *mod = NULL;
    {
        pthread_mutex_lock(&cache->pool_mutex);
        mod = cache_find(cache, name);
        pthread_mutex_unlock(&cache->pool_mutex);
    }
    if (!mod) {
        int rc = hl_cap_wasm_load(cache, name, app_vfs, app_dir);
        if (rc != 0) {
            if (err_msg) *err_msg = rc == HL_WASM_ERR_NOT_FOUND ? err_not_found
                                  : rc == HL_WASM_ERR_TIMEOUT   ? err_timeout
                                                                : err_load;
            return NULL;
        }
        pthread_mutex_lock(&cache->pool_mutex);
        mod = cache_find(cache, name);
        pthread_mutex_unlock(&cache->pool_mutex);
        if (!mod) {
            if (err_msg) *err_msg = err_internal;
            return NULL;
        }
    }
    /* The same rule as compute.call: a Memory64 module needs AOT (the fast
     * interpreter + memory64 pairing is one WAMR does not support).
     * compute.instance / compute.stream / a WASM db.udf ran it anyway. */
    if (mod->is_memory64 && !mod->is_aot) {
        if (err_msg) *err_msg = "memory64_requires_aot";
        return NULL;
    }

    /* Reserve a live-instance slot and its bytes before instantiating
     * (audit 10): heap, the growth it may make and stack. Handed back on every
     * failure below and when the instance is destroyed. */
    uint64_t inst_bytes = hl_wasm_instance_reservation(heap_size, stack_size);
    if (hl_wasm_live_instance_reserve(cache, inst_bytes) != 0) {
        if (err_msg) *err_msg = "too_many_instances";
        return NULL;
    }

    /* Instantiate - NOT from pool, this is exclusively owned. The instance's
     * own start / ctor functions run here, under a wall-clock watch. Its
     * linear memory is capped at the growth reserved above (audit 15
     * follow-up): it lives across calls, outside every VM heap limit. */
    char error_buf[256];
    error_buf[0] = '\0';
    uint32_t start_ms;
    if (wasm_run_timeout(opts ? opts->timeout_ms : 0, &start_ms) != 0) {
        hl_wasm_live_instance_release(cache, inst_bytes);
        if (err_msg) *err_msg = err_timeout;
        return NULL;
    }
    HlWasmWatch watch = {0};
    if (hl_wasm_watch_arm(&watch, start_ms, NULL) != 0) {
        hl_wasm_live_instance_release(cache, inst_bytes);
        if (err_msg) *err_msg = "watchdog_unavailable";
        return NULL;
    }
    HlWasmLogQuota lq = log_quota_open();   /* start functions (audit 41) */
    wasm_module_inst_t inst = hl_wasm_watch_instantiate_capped(
        &watch, mod->module, stack_size, heap_size,
        persistent_max_pages((wasm_module_t)mod->module, heap_size),
        error_buf, sizeof(error_buf));
    log_quota_close(lq);
    hl_wasm_watch_disarm(&watch);
    if (!inst) {
        hl_wasm_live_instance_release(cache, inst_bytes);
        log_error("[wasm] persistent instantiate '%s' failed: %s", name, error_buf);
        if (err_msg)
            *err_msg = wasm_is_timeout_exception(error_buf) ? err_timeout
                                                            : err_internal;
        return NULL;
    }

    wasm_function_inst_t process_fn = wasm_runtime_lookup_function(inst, "hull_process");
    if (!process_fn) {
        hl_wasm_live_instance_release(cache, inst_bytes);
        log_error("[wasm] module '%s' missing hull_process export", name);
        if (err_msg) *err_msg = err_no_export;
        wasm_runtime_deinstantiate(inst);
        return NULL;
    }

    wasm_exec_env_t exec_env = wasm_runtime_create_exec_env(inst, stack_size);
    if (!exec_env) {
        hl_wasm_live_instance_release(cache, inst_bytes);
        log_error("[wasm] failed to create exec env for persistent '%s'", name);
        if (err_msg) *err_msg = err_internal;
        wasm_runtime_deinstantiate(inst);
        return NULL;
    }

    /* Attach the module's current segment chain, read and counted under
     * mod->mutex (a persistent instance holds it until destroyed). */
    HlWasmChainRef chain = { 0, 0 };
    const char *attach_err = NULL;
    pthread_mutex_lock(&mod->mutex);
    int arc = chain_attach_locked(mod, inst, &chain, &attach_err);
    pthread_mutex_unlock(&mod->mutex);
    if (arc != 0) {
        hl_wasm_live_instance_release(cache, inst_bytes);
        if (err_msg) *err_msg = attach_err;
        wasm_runtime_destroy_exec_env(exec_env);
        wasm_runtime_deinstantiate(inst);
        return NULL;
    }

    /* Allocate struct */
    HlWasmInstance *pi = alloc ? hl_alloc_calloc(alloc, 1, sizeof(*pi))
                               : calloc(1, sizeof(*pi));
    if (!pi) {
        hl_wasm_live_instance_release(cache, inst_bytes);
        if (err_msg) *err_msg = err_internal;
        wasm_runtime_destroy_exec_env(exec_env);
        /* detach the chain attached just above before tearing the instance down */
        pthread_mutex_lock(&mod->mutex);
        chain_detach_locked(mod, inst, &chain);
        pthread_mutex_unlock(&mod->mutex);
        wasm_runtime_deinstantiate(inst);
        return NULL;
    }

    pi->instance   = inst;
    pi->exec_env   = exec_env;
    pi->process_fn = process_fn;
    pi->module     = mod;
    pi->cache      = cache;
    snprintf(pi->name, sizeof(pi->name), "%s", name);
    pi->heap_size  = heap_size;
    pi->stack_size = stack_size;
    pi->alloc      = alloc;
    pi->chain      = chain;

    /* Store optional defaults from opts */
    if (opts) {
        pi->default_gas        = opts->gas;
        pi->default_timeout_ms = opts->timeout_ms;
        pi->default_max_input  = opts->max_input;
        pi->default_max_output = opts->max_output;
    }

    log_debug("[wasm] persistent instance '%s' created (heap=%u, stack=%u)",
              name, heap_size, stack_size);
    return pi;
}

/* ── Persistent instance: call_buf ─────────────────────────────────── */

/* Core persistent-instance call. `busy_owned` = 1 means the caller already owns
 * the instance's busy reservation (the async worker, whose submission set busy=1);
 * it then bypasses the busy REJECT so it can run the in-flight call. `busy_owned`
 * = 0 is the synchronous path, which rejects when a call is already in flight. The
 * busy flag itself is owned by the async submission lifecycle (binding sets it at
 * submit; done_fn/cancel_fn clear it exactly once); this function never mutates
 * it. See hl_cap_wasm_instance_call_buf / _async below. */
static int instance_call_buf_run(HlWasmInstance *pi,
                                  const void *input, size_t input_len,
                                  HlWasmBuffer **output_buf,
                                  const HlWasmCallOpts *opts,
                                  HlWasmCallbackFn callback_fn, void *callback_ctx,
                                  HlAllocator *alloc, const char **err_msg,
                                  int busy_owned, HlWasmWatch *watch)
{
    static const char *err_internal  = "internal_error";
    static const char *err_gas       = "gas_exhausted";
    static const char *err_output    = "output_too_small";
    static const char *err_input     = "input_too_large";
    static const char *err_call      = "call_failed";
    static const char *err_closed    = "instance_closed";
    static const char *err_busy      = "instance_busy";

    if (!pi || !output_buf) {
        if (err_msg) *err_msg = err_internal;
        return HL_WASM_ERR_INTERNAL;
    }
    *output_buf = NULL;

    /* Malformed span request: reject BEFORE instance acquisition / buffer borrow,
     * fail closed with no state change (item D). */
    if (spans_req_malformed(opts)) {
        if (err_msg) *err_msg = "bad_spans";
        return HL_WASM_ERR_INTERNAL;
    }

    if (pi->closed) {
        if (err_msg) *err_msg = err_closed;
        return HL_WASM_ERR_INTERNAL;
    }
    /* Synchronous callers reject when a call is in flight; the async worker owns
     * the reservation and runs through it. */
    if (!busy_owned && atomic_load(&pi->busy)) {
        if (err_msg) *err_msg = err_busy;
        return HL_WASM_ERR_INTERNAL;
    }

    /* D1 (mapped-spans): a spans call is mutually exclusive with module segments.
     * A persistent instance attaches its segment chain at creation, so a span
     * chain cannot also be attached (WAMR one-chain-per-instance). Decide under
     * pi->module->mutex BEFORE any span borrow / heap creation; a rejection leaves
     * the instance untouched. */
    int have_spans = (opts && opts->spans && opts->span_count > 0);
    if (have_spans && pi->module) {
        pthread_mutex_lock(&pi->module->mutex);
        int has_segments = (pi->module->shared_data != NULL);
        pthread_mutex_unlock(&pi->module->mutex);
        if (has_segments) {
            if (err_msg) *err_msg = "spans_with_segments";
            return HL_WASM_ERR_INTERNAL;
        }
    }

    /* Resolve per-call opts → instance defaults → global defaults */
    uint64_t max_input  = opts && opts->max_input  ? opts->max_input
                        : pi->default_max_input    ? pi->default_max_input
                        : HL_WASM_DEFAULT_MAX_INPUT;
    uint64_t max_output = opts && opts->max_output  ? opts->max_output
                        : pi->default_max_output    ? pi->default_max_output
                        : HL_WASM_DEFAULT_MAX_OUTPUT;
    int64_t  gas        = opts && opts->gas          ? opts->gas
                        : pi->default_gas            ? pi->default_gas
                        : HL_WASM_DEFAULT_GAS;
    if (gas <= 0) gas = HL_WASM_DEFAULT_GAS;   /* see the call path above */

    {
        uint64_t io_max = (pi->module && pi->module->is_memory64)
                        ? HL_WASM64_MAX_IO_SIZE : HL_WASM_MAX_IO_SIZE;
        if (max_input > io_max)  max_input = io_max;
        if (max_output > io_max) max_output = io_max;
    }
    if (gas > HL_WASM_MAX_GAS)            gas = HL_WASM_MAX_GAS;

    if (input_len > max_input) {
        if (err_msg) *err_msg = err_input;
        return HL_WASM_ERR_INPUT;
    }

    wasm_module_inst_t inst = (wasm_module_inst_t)pi->instance;
    wasm_exec_env_t exec_env = (wasm_exec_env_t)pi->exec_env;
    wasm_function_inst_t process_fn = (wasm_function_inst_t)pi->process_fn;

    /* Clear any stale exception from prior call (recover from gas exhaustion) */
    wasm_runtime_clear_exception(inst);

    /* Set gas */
    if (gas > 0) {
        if (gas > INT_MAX)
            log_warn("[wasm] gas %" PRId64 " exceeds INT_MAX, clamped", gas);
        int gas_int = (gas > INT_MAX) ? INT_MAX : (int)gas;
        wasm_runtime_set_instruction_count_limit(exec_env, gas_int);
    }

    /* Build + attach the per-invocation span set to the persistent instance, on
     * the executing thread. On any add/attach failure, roll the partial set back
     * and return -- the instance is left as it was (no chain leaked). Detached
     * again on every exit below so the next call starts chain-free. */
    HlWasmSpanSet span_set;
    int spans_active = 0;
    if (have_spans) {
        hl_wasm_span_set_init(&span_set,
                              pi->module ? pi->module->is_memory64 : 0);
        const char *span_err = NULL;
        int failed = 0;
        for (int i = 0; i < opts->span_count && !failed; i++) {
            if (hl_wasm_span_set_add(&span_set, opts->spans[i].buf,
                                     opts->spans[i].name, &span_err) != 0)
                failed = 1;
        }
        if (!failed && hl_wasm_span_set_attach(&span_set, inst, &span_err) != 0)
            failed = 1;
        if (failed) {
            span_set_finish(pi->cache, &span_set);
            if (err_msg) *err_msg = span_err ? span_err : "span_attach_failed";
            return HL_WASM_ERR_INTERNAL;
        }
        spans_active = 1;
    }

    int ret = HL_WASM_ERR_INTERNAL;

    /* Allocate I/O in WASM linear memory */
    void *native_in = NULL;
    uint64_t wasm_in_ptr = 0;
    if (input_len > 0) {
        wasm_in_ptr = wasm_runtime_module_malloc(inst, (uint64_t)input_len, &native_in);
        if (!wasm_in_ptr || !native_in ||
            !range_in_linear_memory(inst, wasm_in_ptr, (uint64_t)input_len)) {
            if (err_msg) *err_msg = err_internal;
            if (spans_active) span_set_finish(pi->cache, &span_set);
            return HL_WASM_ERR_INTERNAL;
        }
        memcpy(native_in, input, input_len);
    }

    void *native_out = NULL;
    uint64_t wasm_out_ptr = 0;
    if (max_output > 0) {
        wasm_out_ptr = wasm_runtime_module_malloc(inst, (uint64_t)max_output, &native_out);
        if (!wasm_out_ptr || !native_out ||
            !range_in_linear_memory(inst, wasm_out_ptr, max_output)) {
            if (err_msg) *err_msg = err_internal;
            if (wasm_in_ptr) wasm_runtime_module_free(inst, wasm_in_ptr);
            if (spans_active) span_set_finish(pi->cache, &span_set);
            return HL_WASM_ERR_INTERNAL;
        }
    }

    /* The instance's segment chain must be the module's current one, or
     * DATA_INFO advertises segments that are not attached: one created
     * before compute.segment() added any attaches them now (a change is
     * refused while an instance holds the chain, so an attached instance is
     * always current). A spans call carries no module chain (D1 above). */
    const HlWasmSharedData *pi_sd = NULL;
    if (pi->module && !have_spans) {
        const char *attach_err = NULL;
        int arc = 0;
        pthread_mutex_lock(&pi->module->mutex);
        if (pi->chain.gen != pi->module->chain_gen && !pi->chain.attached)
            arc = chain_attach_locked(pi->module, inst, &pi->chain, &attach_err);
        pi_sd = pi->module->shared_data;
        pthread_mutex_unlock(&pi->module->mutex);
        if (arc != 0) {
            if (err_msg) *err_msg = attach_err;
            if (wasm_in_ptr)  wasm_runtime_module_free(inst, wasm_in_ptr);
            if (wasm_out_ptr) wasm_runtime_module_free(inst, wasm_out_ptr);
            return HL_WASM_ERR_INTERNAL;
        }
    }

    /* Save and set thread-local callback context */
    HlHostCallCtx saved_ctx = tl_host_ctx;
    (void)log_quota_open();   /* the call's own quota (audit 41) */
    tl_host_ctx.fn = callback_fn;
    tl_host_ctx.ctx = callback_ctx;
    tl_host_ctx.shared_data = pi_sd;
    tl_host_ctx.spans = spans_active ? &span_set : NULL;

    int is_mem64 = pi->module ? pi->module->is_memory64 : 0;
    uint32_t argv[9];
    int argc_call;
    if (is_mem64) {
        argv[0] = (uint32_t)(wasm_in_ptr);        argv[1] = (uint32_t)(wasm_in_ptr >> 32);
        argv[2] = (uint32_t)(input_len);           argv[3] = (uint32_t)((uint64_t)input_len >> 32);
        argv[4] = (uint32_t)(wasm_out_ptr);        argv[5] = (uint32_t)(wasm_out_ptr >> 32);
        argv[6] = (uint32_t)(max_output);          argv[7] = (uint32_t)(max_output >> 32);
        argc_call = 8;
    } else {
        if (wasm_in_ptr > UINT32_MAX || wasm_out_ptr > UINT32_MAX) {
            if (err_msg) *err_msg = err_internal;
            goto cleanup_bufs_err;
        }
        argv[0] = (uint32_t)wasm_in_ptr;
        argv[1] = (uint32_t)input_len;
        argv[2] = (uint32_t)wasm_out_ptr;
        argv[3] = (uint32_t)max_output;
        argc_call = 4;
    }

    /* Guest time is the run's work, charged by the dispatcher (see
     * call_buf_impl; audit convergence §6.2). */
    hl_wasm_watch_bind(watch, inst);
    int call_ok = wasm_runtime_call_wasm(exec_env, process_fn,
                                         (uint32_t)argc_call, argv);
    hl_wasm_watch_bind(watch, NULL);
    if (!call_ok) {
        const char *exception = wasm_runtime_get_exception(inst);
        if (wasm_is_gas_exception(exception)) {
            if (err_msg) *err_msg = err_gas;
            ret = HL_WASM_ERR_GAS;
        } else if (wasm_is_timeout_exception(exception)) {
            log_warn("[wasm] '%s' stopped by the compute timeout", pi->name);
            if (err_msg) *err_msg = err_timeout;
            ret = HL_WASM_ERR_TIMEOUT;
        } else {
            if (err_msg) *err_msg = err_call;
        }
        goto cleanup_bufs_err;
    }

    int32_t result = (int32_t)argv[0];
    if (result < 0) {
        if (result == -2) {
            if (err_msg) *err_msg = err_output;
            ret = HL_WASM_ERR_OUTPUT;
        } else {
            if (err_msg) *err_msg = err_call;
            ret = HL_WASM_ERR_INTERNAL;
        }
        goto cleanup_bufs_err;
    }

    /* A memory.grow during the call may have moved linear memory: take the
     * output's native address again (as call_buf_impl does). */
    if (wasm_out_ptr) {
        native_out = wasm_runtime_addr_app_to_native(inst, wasm_out_ptr);
        if (!native_out) {
            if (err_msg) *err_msg = err_internal;
            goto cleanup_bufs_err;
        }
    }

    /* A guest that reports more bytes than the output buffer it was given
     * holds is an output error, not an empty success (audit 18). */
    if ((uint64_t)result > max_output) {
        if (err_msg) *err_msg = err_output;
        ret = HL_WASM_ERR_OUTPUT;
        goto cleanup_bufs_err;
    }

    /* The bytes the host is about to read (or hand out zero-copy) must lie in
     * linear memory as it is after the call - addr_app_to_native above
     * checked only the first one (audit 23). */
    if (wasm_out_ptr &&
        !range_in_linear_memory(inst, wasm_out_ptr, (uint64_t)result)) {
        if (err_msg) *err_msg = err_internal;
        goto cleanup_bufs_err;
    }

    /* An async op's output is taken on its VM's in-flight result total
     * before the host copies it off the heap (audit 29). */
    if (result > 0 && opts &&
        hl_offheap_shared_take(opts->result_hold, (size_t)result) != 0) {
        if (err_msg) *err_msg = "result too large";
        ret = HL_WASM_ERR_OUTPUT;
        goto cleanup_bufs_err;
    }

    /* Success - free input, create OWNED output buffer */
    host_ctx_restore(&saved_ctx);   /* restores (clears) tl_host_ctx.spans before teardown */
    if (wasm_in_ptr) wasm_runtime_module_free(inst, wasm_in_ptr);

    /* Spans back the INPUT (now consumed): detach + tear the set down so the
     * persistent instance is chain-free for the next call. Output is always
     * copied (create_owned), so no instance-checked-out ordering concern. */
    if (spans_active) span_set_finish(pi->cache, &span_set); /* terminal: no re-read */

    if (result > 0) {
        *output_buf = hl_wasm_buffer_create_owned(native_out, (size_t)result, alloc);
    } else {
        *output_buf = hl_wasm_buffer_create_owned(NULL, 0, alloc);
    }

    if (wasm_out_ptr) wasm_runtime_module_free(inst, wasm_out_ptr);

    return (*output_buf) ? HL_WASM_OK : HL_WASM_ERR_INTERNAL;

cleanup_bufs_err:
    host_ctx_restore(&saved_ctx);   /* restores (clears) tl_host_ctx.spans before teardown */
    if (spans_active) span_set_finish(pi->cache, &span_set); /* terminal: no re-read */
    if (wasm_in_ptr)  wasm_runtime_module_free(inst, wasm_in_ptr);
    if (wasm_out_ptr) wasm_runtime_module_free(inst, wasm_out_ptr);
    return ret;
}

/* instance_call_buf_run under a wall-clock watch: per-call timeout_ms, else
 * the instance's, else the default. */
static int instance_call_buf_impl(HlWasmInstance *pi,
                                   const void *input, size_t input_len,
                                   HlWasmBuffer **output_buf,
                                   const HlWasmCallOpts *opts,
                                   HlWasmCallbackFn callback_fn, void *callback_ctx,
                                   HlAllocator *alloc, const char **err_msg,
                                   int busy_owned)
{
    uint32_t timeout_ms = opts && opts->timeout_ms ? opts->timeout_ms
                        : pi ? pi->default_timeout_ms : 0;
    if (wasm_run_timeout(timeout_ms, &timeout_ms) != 0) {
        if (output_buf) *output_buf = NULL;
        if (err_msg) *err_msg = err_timeout;
        return HL_WASM_ERR_TIMEOUT;
    }
    HlWasmWatch watch = {0};
    if (hl_wasm_watch_arm(&watch, timeout_ms, NULL) != 0) {
        if (output_buf) *output_buf = NULL;
        if (err_msg) *err_msg = "watchdog_unavailable";
        return HL_WASM_ERR_INTERNAL;
    }
    int rc = instance_call_buf_run(pi, input, input_len, output_buf, opts,
                                   callback_fn, callback_ctx, alloc, err_msg,
                                   busy_owned, &watch);
    hl_wasm_watch_disarm(&watch);
    return rc;
}

/* Public synchronous entry: rejects when a call is in flight (busy). */
int hl_cap_wasm_instance_call_buf(HlWasmInstance *pi,
                                   const void *input, size_t input_len,
                                   HlWasmBuffer **output_buf,
                                   const HlWasmCallOpts *opts,
                                   HlWasmCallbackFn cb_fn, void *cb_ctx,
                                   HlAllocator *alloc, const char **err_msg)
{
    return instance_call_buf_impl(pi, input, input_len, output_buf, opts,
                                  cb_fn, cb_ctx, alloc, err_msg, 0 /*busy check*/);
}

/* Async-worker entry: the submission already set busy=1 (this call owns it), so
 * the busy REJECT is bypassed. Only worker_wasm.c should call this. */
int hl_cap_wasm_instance_call_buf_async(HlWasmInstance *pi,
                                        const void *input, size_t input_len,
                                        HlWasmBuffer **output_buf,
                                        const HlWasmCallOpts *opts,
                                        HlWasmCallbackFn cb_fn, void *cb_ctx,
                                        HlAllocator *alloc, const char **err_msg)
{
    return instance_call_buf_impl(pi, input, input_len, output_buf, opts,
                                  cb_fn, cb_ctx, alloc, err_msg, 1 /*busy owned*/);
}

/* ── Persistent instance: call (thin wrapper) ──────────────────────── */

static int instance_call_impl(HlWasmInstance *pi,
                              const void *input, size_t input_len,
                              void **output, size_t *output_len,
                              const HlWasmCallOpts *opts,
                              HlWasmCallbackFn cb_fn, void *cb_ctx,
                              HlAllocator *alloc, const char **err_msg,
                              int busy_owned)
{
    if (!output || !output_len) {
        if (err_msg) *err_msg = "internal_error";
        return HL_WASM_ERR_INTERNAL;
    }
    *output = NULL;
    *output_len = 0;

    HlWasmBuffer *buf = NULL;
    int rc = instance_call_buf_impl(pi, input, input_len,
                                    &buf, opts, cb_fn, cb_ctx,
                                    alloc, err_msg, busy_owned);
    if (rc != HL_WASM_OK)
        return rc;

    if (buf) {
        size_t buf_len = hl_wasm_buffer_len(buf);
        if (buf_len > 0) {
            *output = hl_wasm_buffer_materialize(buf, output_len, alloc);
            hl_wasm_buffer_destroy(buf);
            hl_alloc_free(alloc, buf, sizeof(*buf));
            if (!*output) {
                if (err_msg) *err_msg = "internal_error";
                return HL_WASM_ERR_INTERNAL;
            }
        } else {
            hl_wasm_buffer_destroy(buf);
            hl_alloc_free(alloc, buf, sizeof(*buf));
        }
    }
    return HL_WASM_OK;
}

/* Public synchronous wrapper (rejects when busy). */
int hl_cap_wasm_instance_call(HlWasmInstance *pi,
                               const void *input, size_t input_len,
                               void **output, size_t *output_len,
                               const HlWasmCallOpts *opts,
                               HlWasmCallbackFn cb_fn, void *cb_ctx,
                               HlAllocator *alloc, const char **err_msg)
{
    return instance_call_impl(pi, input, input_len, output, output_len, opts,
                              cb_fn, cb_ctx, alloc, err_msg, 0 /*busy check*/);
}

/* Async-worker wrapper (busy owned by the submission; bypasses the reject). */
int hl_cap_wasm_instance_call_async(HlWasmInstance *pi,
                                     const void *input, size_t input_len,
                                     void **output, size_t *output_len,
                                     const HlWasmCallOpts *opts,
                                     HlWasmCallbackFn cb_fn, void *cb_ctx,
                                     HlAllocator *alloc, const char **err_msg)
{
    return instance_call_impl(pi, input, input_len, output, output_len, opts,
                              cb_fn, cb_ctx, alloc, err_msg, 1 /*busy owned*/);
}

/* ── Persistent instance: destroy ──────────────────────────────────── */

void hl_cap_wasm_instance_destroy(HlWasmInstance *pi)
{
    if (!pi || pi->closed)
        return;

    if (atomic_load(&pi->busy)) {
        /* An async call is running on a worker. Free it when that call
         * completes (hl_cap_wasm_instance_release_busy). This returned
         * without recording anything, and the bindings drop their pointer
         * on close, so the instance - its linear memory and exec env - was
         * never freed. `closed` stays clear: the worker reads it. */
        pi->destroy_pending = 1;
        return;
    }

    pi->closed = 1;

    if (pi->exec_env)
        wasm_runtime_destroy_exec_env((wasm_exec_env_t)pi->exec_env);
    if (pi->instance) {
        /* Detach any attached shared heap (the module's segment chain) BEFORE
         * deinstantiate -- a persistent instance attaches the chain at creation
         * and, like a pooled instance, is never auto-detached by deinstantiate.
         * Leaving it attached keeps the chain head's attached_count > 0, which
         * makes the later hl_wasm_free_shared_data destroy fail and RETAIN the
         * whole HlWasmSharedData (a leak). Mirrors hl_wasm_pool_drain. No-op when
         * nothing is attached. */
        if (pi->module) {
            pthread_mutex_lock(&pi->module->mutex);
            chain_detach_locked(pi->module, (wasm_module_inst_t)pi->instance,
                                &pi->chain);
            pthread_mutex_unlock(&pi->module->mutex);
        } else {
            wasm_runtime_detach_shared_heap((wasm_module_inst_t)pi->instance);
        }
        pi->chain.attached = 0;
        wasm_runtime_deinstantiate((wasm_module_inst_t)pi->instance);
    }

    pi->exec_env   = NULL;
    pi->instance   = NULL;
    pi->process_fn = NULL;

    if (pi->cache)
        hl_wasm_live_instance_release(pi->cache,
            hl_wasm_instance_reservation(pi->heap_size, pi->stack_size));

    log_debug("[wasm] persistent instance '%s' destroyed", pi->name);

    if (pi->alloc)
        hl_alloc_free(pi->alloc, pi, sizeof(*pi));
    else
        free(pi);
}

void hl_cap_wasm_instance_release_busy(HlWasmInstance *pi)
{
    if (!pi) return;
    atomic_store(&pi->busy, 0);
    if (pi->destroy_pending)
        hl_cap_wasm_instance_destroy(pi);
}

/* ── Streaming I/O context helpers (for wasm_stream.c) ─────────────── */

void hl_cap_wasm_set_stream_ctx(uint32_t flags, uint32_t chunk_index)
{
    tl_host_ctx.stream_flags = flags;
    tl_host_ctx.stream_chunk_index = chunk_index;
}

void hl_cap_wasm_clear_stream_ctx(void)
{
    tl_host_ctx.stream_flags = 0;
    tl_host_ctx.stream_chunk_index = 0;
}

#endif /* HL_ENABLE_WASM */
