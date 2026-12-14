/**
 * @file cap/wasm.h
 * @brief WASM compute capability (WAMR-backed).
 *
 * Module cache + lifecycle + call dispatch for compute-only WASM plugins.
 *
 * @par Plugin ABI:
 *   Plugins export `hull_process(in_ptr, in_len, out_ptr, out_max) -> bytes_written`.
 *   Optional: `hull_version() -> int`. Single import: `env.host_call(op, ptr, len) -> int`
 *   with opcodes `LOG=0x01`, `DATA_INFO=0x02`, `CALLBACK=0x10`.
 *
 * @par No I/O:
 *   No WASI imports. No filesystem, no network, no time. Pure
 *   computation. State must be passed in via the input buffer or via
 *   shared data segments (`compute.segment(name, slot, bytes)`).
 *
 * @par Execution:
 *   - Gas-metered (default 100M instructions per call).
 *   - Memory-capped (default 2 MiB heap; configurable to ~4 GiB).
 *   - AOT-compiled when `wamrc` is available; fast-interpreter fallback.
 *   - Instance pool per module (pool size 8) reuses linear memory.
 *
 * @par Compile-time:
 *   Gated by `HL_ENABLE_WASM`. `make HL_ENABLE_WASM=0` drops the whole
 *   subsystem (~256 KB).
 *
 * @par Related docs:
 *   `docs/wamr_architecture.md` for full design + status.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef HL_CAP_WASM_H
#define HL_CAP_WASM_H

#ifdef HL_ENABLE_WASM

#include "hull/limits/wasm.h"
#include "hull/shared/offheap.h"  /* HlOffheapShared (audit 29) */

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

/* Forward declarations */
struct HlVfs;
typedef struct HlAllocator HlAllocator;

#include <stdatomic.h>

/* ── Instance pool ─────────────────────────────────────────────────── */

/* Which module segment chain an instance carries. `gen` is the module's
 * chain_gen when the instance was made or last re-attached; `attached` is 1
 * when the module's chain is attached to it (and counted in
 * HlWasmModule.chain_attached). An instance whose gen is stale - segments
 * changed while it was out of the pool (a zero-copy result held it, or it ran
 * a spans call) - is destroyed on release, never pooled: pooled, it ran
 * without the segments DATA_INFO advertised. */
typedef struct {
    uint32_t gen;
    int      attached;
} HlWasmChainRef;

typedef struct {
    void    *instance;      /* wasm_module_inst_t */
    void    *exec_env;      /* wasm_exec_env_t */
    void    *process_fn;    /* wasm_function_inst_t (cached hull_process) */
    uint32_t heap_size;
    uint32_t stack_size;
    HlWasmChainRef chain;
} HlWasmPoolEntry;

typedef struct {
    HlWasmPoolEntry entries[HL_WASM_POOL_MAX];
    int count;
} HlWasmPool;

/* ── Shared data segments ──────────────────────────────────────────── */

/* One named data segment within a module's shared data */
typedef struct HlWasmDataSegment {
    char     name[64];       /* segment name (e.g. "graph", "landmarks") */
    void    *shared_heap;    /* wasm_shared_heap_t for this segment */
    void    *host_addr;      /* native pointer to data start */
    size_t   size;           /* logical data size in bytes (visible to WASM) */
    size_t   alloc_size;     /* page-aligned mmap size (for munmap) */
    uint64_t wasm_addr;      /* WASM-space start address (computed on chain) */
    int      is_mmap;        /* 1 = pre_alloc'd (caller owns backing), 0 = we own */
    /* The caller's pin on a zero-copy backing (is_mmap): released, through
     * pin_release, only once the descriptor that references the backing is
     * gone. Holding it is what stops mmap.close() / GC unmapping memory a
     * live segment still points at. NULL when not pinned. */
    void    *pin;
    void   (*pin_release)(void *pin);
} HlWasmDataSegment;

/* All shared data for a module - segments chained into one shared heap */
typedef struct HlWasmSharedData {
    HlWasmDataSegment segments[HL_WASM_MAX_DATA_SEGMENTS];
    int               count;            /* number of active segments */
    void             *chain_head;       /* wasm_shared_heap_t chain head (for attach) */
} HlWasmSharedData;

/* ── Module cache ──────────────────────────────────────────────────── */

#define HL_WASM_CACHE_MAX 64

typedef struct {
    char     name[256];
    void    *module;        /* wasm_module_t (opaque to callers) */
    uint8_t *wasm_buf;      /* owned buffer passed to wasm_runtime_load */
    uint32_t wasm_buf_len;
    int      is_aot;
    int      is_memory64;  /* 1 = Memory64 module (i64 addresses) */
    uint32_t abi_version;
    HlWasmPool pool;       /* per-module instance pool */
    HlWasmSharedData *shared_data;  /* NULL until compute.data() called */
    pthread_mutex_t mutex;  /* guards pool + shared_data for this module */
    /* Count of async compute calls (pooled or persistent) currently in
     * flight on this module. A worker thread may hold a snapshot of
     * shared_data/chain_head taken under mutex in pool_acquire / the
     * persistent path and use it unlocked during its gas-metered call;
     * hl_cap_wasm_data_load refuses to free/rebuild segments while this
     * is non-zero to avoid a use-after-free. Touched ONLY on the event-
     * loop thread (async submit/completion + data_load all run there),
     * so it is a plain int and needs no atomics/lock. */
    int inflight_async;
    /* Bumped (under mutex) on every segment change; see HlWasmChainRef. */
    uint32_t chain_gen;
    /* Instances (pooled or not) with the module's segment chain attached -
     * exactly the attachments WAMR counts on the chain head, in a uint8 that
     * wraps. Bounded by HL_WASM_MAX_CHAIN_ATTACH; every teardown detaches. A
     * segment change is refused while any instance outside the pool still
     * holds the chain (guarded by mutex). */
    int chain_attached;
    /* Linear memory of the load-time probe instance (8 KiB app heap), start
     * function included; 0 when the probe did not instantiate. The pool
     * bound: an instance holding more than this + its own heap_size (in
     * pages) grew with memory.grow and is not pooled (audit 29). */
    uint64_t probe_linear_bytes;
} HlWasmModule;

/* Forward decl - the full ShSealArena type lives in sh_seal_arena.h.
 * We embed by value to avoid a heap allocation for the per-process
 * WAMR native-symbol table. */
struct ShSealArena;

/* An embedded AOT module mapped and relocated before the kernel sandbox
 * (hl_cap_wasm_preload_aot): its code pages exist, nothing of it has run.
 * The first hl_cap_wasm_load of the name adopts it. */
typedef enum {
    HL_WASM_PRELOAD_MAPPED = 0,  /* module mapped, waiting for its first load */
    HL_WASM_PRELOAD_FALLBACK,    /* AOT unusable (stamp): run the .wasm */
    HL_WASM_PRELOAD_REFUSED,     /* AOT failed to load, or was refused */
} HlWasmPreloadState;

typedef struct HlWasmPreloaded {
    char      name[256];
    void     *module;     /* wasm_module_t; NULL unless MAPPED */
    uint8_t  *buf;        /* the bytes WAMR borrows; freed with the module */
    uint32_t  buf_len;
    HlWasmPreloadState state;
    char      why[128];   /* REFUSED: the reason every later load reports */
} HlWasmPreloaded;

typedef struct HlWasmCache {
    HlWasmModule modules[HL_WASM_CACHE_MAX];
    int          count;
    int          initialized;
    pthread_mutex_t pool_mutex; /* guards cache-level operations (module insertion/lookup) */
    /* Sealed arena holding WAMR's NativeSymbol table after init.
     * WAMR qsorts the table in place during wasm_runtime_full_init
     * (vendor/wamr/core/iwasm/common/wasm_native.c:283); afterwards
     * the table is only ever bsearched.  Hull seals the arena
     * AFTER the qsort so subsequent reads happen against an mprotect-
     * RO mapping, and any heap-write primitive against the table
     * faults instead of pivoting the host_call dispatcher. */
    struct ShSealArena *native_arena;  /* NULL until init succeeds */
    /* Live persistent instances and the heap + stack bytes they reserve,
     * bounded by max_live_instances (0 = HL_WASM_MAX_LIVE_INSTANCES) and
     * HL_WASM_MAX_LIVE_INSTANCE_BYTES. Guarded by pool_mutex. */
    int          live_instances;
    uint64_t     live_instance_bytes;
    int          max_live_instances;
    /* Per-invocation span sets whose teardown could not destroy every heap
     * (audit 44): kept here, heap handles and mmap borrows included, and
     * retried by hl_cap_wasm_destroy. Guarded by pool_mutex. */
    struct HlWasmRetainedSpans *retained_spans;
    /* AOT modules preloaded before the sandbox and not yet adopted, and
     * the names whose AOT the preload or a load refused. AOT is mapped
     * only by the preload (the Linux sandbox refuses executable mappings;
     * a load after it killed the process). Guarded by pool_mutex. */
    HlWasmPreloaded preloaded[HL_WASM_CACHE_MAX];
    int          preloaded_count;
    /* preloaded[i] taken by a load in progress (its ABI probe runs
     * unlocked): another load of the same name waits on preload_cond. */
    unsigned char preload_busy[HL_WASM_CACHE_MAX];
    pthread_cond_t preload_cond;
} HlWasmCache;

/* ── Call options ──────────────────────────────────────────────────── */

struct HlMappedBuffer; /* fwd decl (include/hull/cap/fs.h) - avoids a heavy include */

/* One requested per-invocation mapped span (the public `spans={}` API).
 * The binding resolves each entry to a windowed
 * HlMappedBuffer and a validated name; the C layer attaches them read-only for
 * one invocation (cap/wasm_spans.c) and detaches on every exit.
 *
 * Ownership: `name`/`buf` are BORROWED. For a SYNC call the array + names may
 * live on the binding stack (valid for the whole synchronous call). For an ASYNC
 * call the binding MUST deep-copy the names and array and pin each buffer before
 * submit -- an async op must never retain a
 * runtime-managed (Lua/JS) name or array pointer. */
typedef struct HlWasmSpanReq {
    const char            *name;   /* span name: 1..63 bytes, no embedded NUL,
                                      unique within the request. */
    struct HlMappedBuffer *buf;    /* windowed mapping to attach read-only. */
} HlWasmSpanReq;

typedef struct {
    uint64_t max_input;     /* default: 1 MB, max: 16 GB (Memory64) / 256 MB (WASM32) */
    uint64_t max_output;    /* default: 1 MB, max: 16 GB (Memory64) / 256 MB (WASM32) */
    uint32_t heap_size;     /* default: 2 MB, max: ~4 GB */
    uint32_t stack_size;    /* default: 64 KB, max: 8 MB */
    int64_t  gas;           /* default: 10M, max: 100B instructions.
                             * WAMR's API takes int, so values > INT_MAX
                             * (~2.1B) are clamped with a log warning.
                             * Meters INTERPRETED code only: WAMR's AOT code
                             * is never metered. */
    uint32_t timeout_ms;    /* wall-clock bound on one call (instantiation
                             * included), enforced by the watchdog for AOT and
                             * interpreted code alike. 0 = default (10 s),
                             * max HL_WASM_MAX_TIMEOUT_MS. */
    /* Per-invocation mapped spans. NULL/0 => a plain call (no span
     * set). Invariant: spans != NULL iff span_count > 0, and
     * 0 <= span_count <= HL_WASM_MAX_SPANS. Consumed by the C call layer in item
     * D; parsed + validated by the binding in item C. */
    const HlWasmSpanReq *spans;
    int                  span_count;
    /* An async op's result share (audit 29): the output's size is taken on
     * the submitting VM's async_result_bytes before the host copies it, and
     * the call fails "result too large" when the take is refused. NULL = not
     * counted (sync calls, whose copy lands on the VM heap). */
    HlOffheapShared     *result_hold;
} HlWasmCallOpts;

/* Clamp options to the configured ceilings (rt->wasm_config: CLI > manifest >
 * compile-time). cfg_* = 0 is "no ceiling configured". A value above its
 * ceiling comes down to it, and with @p fill_unset an unset one (0) takes the
 * ceiling. Header-inline so the base's db.udf bindings use it without the
 * composed wasm feature. */
static inline void hl_cap_wasm_clamp_impl(HlWasmCallOpts *opts, int fill_unset,
                                          uint64_t cfg_max_input,
                                          uint64_t cfg_max_output,
                                          uint32_t cfg_heap, uint32_t cfg_stack,
                                          int64_t cfg_gas, uint32_t cfg_timeout_ms)
{
    if (!opts) return;
    #define HL_WASM_CLAMP_VAL(field, cfg) do {         if ((cfg) && (opts->field ? opts->field > (cfg) : fill_unset))             opts->field = (cfg);     } while (0)
    HL_WASM_CLAMP_VAL(max_input,  cfg_max_input);
    HL_WASM_CLAMP_VAL(max_output, cfg_max_output);
    HL_WASM_CLAMP_VAL(heap_size,  cfg_heap);
    HL_WASM_CLAMP_VAL(stack_size, cfg_stack);
    HL_WASM_CLAMP_VAL(timeout_ms, cfg_timeout_ms);
    #undef HL_WASM_CLAMP_VAL
    if (opts->gas < 0) opts->gas = 0;   /* negative = default, not unmetered */
    if (cfg_gas > 0 && (opts->gas ? opts->gas > cfg_gas : fill_unset))
        opts->gas = cfg_gas;
}

/* A one-off call, or an instance being created: a call may ask for less than
 * the ceiling, never more; unset, it gets the ceiling. */
static inline void hl_cap_wasm_clamp_opts(HlWasmCallOpts *opts,
                                          uint64_t cfg_max_input,
                                          uint64_t cfg_max_output,
                                          uint32_t cfg_heap, uint32_t cfg_stack,
                                          int64_t cfg_gas, uint32_t cfg_timeout_ms)
{
    hl_cap_wasm_clamp_impl(opts, 1, cfg_max_input, cfg_max_output, cfg_heap,
                           cfg_stack, cfg_gas, cfg_timeout_ms);
}

/* A call on a persistent instance: only lowers what the call set, so an unset
 * field falls to the instance's own default (itself clamped at creation) -
 * per-call, then instance default, the ceiling over both (round-6 L2). */
static inline void hl_cap_wasm_cap_call_opts(HlWasmCallOpts *opts,
                                             uint64_t cfg_max_input,
                                             uint64_t cfg_max_output,
                                             uint32_t cfg_heap, uint32_t cfg_stack,
                                             int64_t cfg_gas, uint32_t cfg_timeout_ms)
{
    hl_cap_wasm_clamp_impl(opts, 0, cfg_max_input, cfg_max_output, cfg_heap,
                           cfg_stack, cfg_gas, cfg_timeout_ms);
}

/* ── Callback support ──────────────────────────────────────────────── */

/*
 * Callback function type: called when WASM invokes host_call(CALLBACK, id, ptr, len).
 * Returns bytes written to out_buf, or -1 on error.
 */
typedef int (*HlWasmCallbackFn)(int id, const void *in, size_t in_len,
                                void *out_buf, size_t out_max, void *user_data);

/* ── host_call opcodes ─────────────────────────────────────────────── */

#define HL_WASM_OP_LOG       0x01
#define HL_WASM_OP_DATA_INFO 0x02
#define HL_WASM_OP_STREAM    0x03
#define HL_WASM_OP_SPAN_INFO 0x04
#define HL_WASM_OP_CALLBACK  0x10

/* ── Mapped-span metadata query (host_call SPAN_INFO, mapped-spans item E) ──────
 *
 * host_call(HL_WASM_OP_SPAN_INFO, ptr, idx):
 *   - idx == -1  -> returns the span count for the current invocation (>= 0);
 *     `ptr` is ignored. No active span set => 0.
 *   - 0 <= idx < count -> writes the span's HlSpanMetaV1 record into guest linear
 *     memory at `ptr` and returns the FULL required struct_size (96). cbSize
 *     convention: the caller pre-writes its buffer capacity into the record's
 *     struct_size field (offset 2, u16) BEFORE the call; the host reads it, bounds
 *     it to [4, 4096], and writes min(cap, 96) bytes (a short cap is a legal
 *     prefix write, never an error). Forward-compatible truncation.
 *   - idx >= count (or idx < -1) -> returns 0 (no write).
 *   - invalid `ptr` (fails linear-memory validation for the advertised capacity)
 *     or malformed cap -> returns -1.
 *
 * `ptr` is an UNSIGNED 32-bit app offset (no sign extension). This is a fixed
 * property of the (i32,i32,i32)->i32 host_call ABI, NOT a host-side high-address
 * rejection: an address at or above UINT32_MAX is simply unrepresentable in the
 * operand, so a Memory64 guest MUST place its scratch record below 4 GiB. The
 * eventual 3b SDK is responsible for rejecting/trapping BEFORE narrowing a
 * scratch pointer above UINT32_MAX (that behaviour belongs in 3b's Memory64
 * tests). The record is 96 bytes, little-endian, packed; decode BY OFFSET (do
 * not cast). */
#define HL_SPAN_META_V1_SIZE      96
#define HL_SPAN_META_OFF_VERSION   0  /* u16, = 1 */
#define HL_SPAN_META_OFF_STRUCTSZ  2  /* u16, = 96 (also the caller's advertised cap) */
#define HL_SPAN_META_OFF_FLAGS     4  /* u32, bit0 = read-only */
#define HL_SPAN_META_OFF_NAME      8  /* char[64], NUL-terminated */
#define HL_SPAN_META_OFF_BASE     72  /* u64, guest WASM address of window[0] */
#define HL_SPAN_META_OFF_LEN      80  /* u64, window length in bytes */
#define HL_SPAN_META_OFF_FOFFSET  88  /* u64, 64-bit logical file offset of window[0] */
#define HL_SPAN_META_FLAG_RO       0x1

/* Stream metadata sub-queries (len parameter to host_call) */
#define HL_WASM_STREAM_FLAGS        0
#define HL_WASM_STREAM_CHUNK_INDEX  1

/* Stream flag bits (returned by STREAM_FLAGS query) */
#define HL_WASM_STREAM_FLAG_LAST    0x01
#define HL_WASM_STREAM_FLAG_FIRST   0x02

/* ── Error codes ───────────────────────────────────────────────────── */

typedef enum {
    HL_WASM_OK             =  0,
    HL_WASM_ERR_NOT_FOUND  = -1,
    HL_WASM_ERR_GAS        = -2,
    HL_WASM_ERR_OUTPUT     = -3,
    HL_WASM_ERR_INPUT      = -4,
    HL_WASM_ERR_INTERNAL   = -5,
    HL_WASM_ERR_LOAD       = -6,
    HL_WASM_ERR_ABI        = -7,
    HL_WASM_ERR_TIMEOUT    = -8,   /* the wall-clock watchdog stopped it */
} HlWasmError;

/* Forward declaration */
struct HlWasmBuffer;

/* ── Persistent WASM instance ──────────────────────────────────────── */

typedef struct HlWasmInstance {
    void        *instance;      /* wasm_module_inst_t */
    void        *exec_env;      /* wasm_exec_env_t */
    void        *process_fn;    /* wasm_function_inst_t */
    HlWasmModule *module;       /* borrowed from cache */
    HlWasmCache  *cache;        /* borrowed */
    char         name[256];
    uint32_t     heap_size;     /* immutable after creation */
    uint32_t     stack_size;    /* immutable after creation */
    int64_t      default_gas;   /* 0 = use HL_WASM_DEFAULT_GAS */
    uint32_t     default_timeout_ms; /* 0 = use HL_WASM_DEFAULT_TIMEOUT_MS */
    HlWasmChainRef chain;       /* the module chain it carries (mod->mutex) */
    uint64_t     default_max_input;
    uint64_t     default_max_output;
    int          closed;
    atomic_int   busy;          /* 1 = async call in flight */
    int          destroy_pending; /* closed while busy (event-loop thread only) */
    HlAllocator *alloc;
} HlWasmInstance;

/* The largest input a call accepts: per-call max_input, else the instance's
 * default (@p pi, NULL for a pooled call), else HL_WASM_DEFAULT_MAX_INPUT,
 * clamped to the module's I/O ceiling (@p mod NULL: the Memory64 one). The
 * resolution the call paths in cap/wasm.c apply, so an async binding refuses
 * an input the worker would refuse BEFORE it copies it (audit 20). */
static inline uint64_t hl_cap_wasm_input_limit(const HlWasmModule *mod,
                                               const HlWasmInstance *pi,
                                               const HlWasmCallOpts *opts)
{
    uint64_t lim = opts && opts->max_input ? opts->max_input
                 : pi && pi->default_max_input ? pi->default_max_input
                 : HL_WASM_DEFAULT_MAX_INPUT;
    uint64_t io_max = mod && !mod->is_memory64 ? HL_WASM_MAX_IO_SIZE
                                               : HL_WASM64_MAX_IO_SIZE;
    return lim > io_max ? io_max : lim;
}

/* ── API ───────────────────────────────────────────────────────────── */

/* hl_cap_wasm_init return codes. 0 = ok; a NEGATIVE value is a genuine WAMR
 * init failure (worth warning about); the POSITIVE HL_CAP_WASM_ABSENT is
 * returned by the base weak stub when the WASM feature was not composed
 * (a compute-free app) - an expected, quiet state, not a failure. */
#define HL_CAP_WASM_ABSENT 1

/**
 * Initialize WAMR runtime and module cache.
 * Returns 0 on success, <0 on real failure, HL_CAP_WASM_ABSENT (>0) when the
 * WASM feature is not composed.
 */
int hl_cap_wasm_init(HlWasmCache *cache);

/**
 * Destroy all cached modules and shut down WAMR runtime.
 */
void hl_cap_wasm_destroy(HlWasmCache *cache);

/**
 * Map and relocate every AOT module a built binary embeds
 * (compute/<name>.aot.<arch>, and AOT bytes saved as compute/<name>.wasm),
 * before the kernel sandbox: WAMR's AOT loader maps the code RW, then RX,
 * and the Linux sandbox refuses executable mappings once applied, killing
 * the process. Runs no guest code (the ABI probe stays at the first
 * hl_cap_wasm_load, under the sandbox). AOT is mapped nowhere else: a
 * module the preload did not map runs its .wasm in the interpreter, or is
 * refused. A no-op without embedded app files (development never loads
 * AOT). Call once, before hl_sandbox_apply_pledge.
 * @return number of modules preloaded, or 0.
 */
int hl_cap_wasm_preload_aot(HlWasmCache *cache, const struct HlVfs *app_vfs);

/**
 * Unload the preloaded AOT modules no load adopted: the app's manifest does
 * not admit compute, so none ever will.
 */
void hl_cap_wasm_preload_drop(HlWasmCache *cache);

/**
 * Load a WASM module by name (an AOT one only if preloaded).
 * Searches: VFS "compute/<name>.aot.<arch>" -> VFS "compute/<name>.wasm"
 *           -> filesystem fallback.
 * Returns 0 on success, negative on error.
 */
int hl_cap_wasm_load(HlWasmCache *cache, const char *name,
                     const struct HlVfs *app_vfs, const char *app_dir);

/**
 * Look up an already-loaded module by name. Returns NULL if not loaded.
 *
 * Thread-safe (takes the cache pool mutex around the lookup). The
 * returned pointer is stable for the cache's lifetime (module slots are
 * append-only and never move). Used by the async worker layer to take a
 * stable module handle at submit time for the in-flight-call counter.
 */
HlWasmModule *hl_cap_wasm_module_lookup(HlWasmCache *cache, const char *name);

/* Process-global count of host_call crossings from WASM. NOT a production API:
 * only declared + defined when HL_WASM_HOST_CALL_COUNTER is set (the mapped-span
 * benchmark's private cap_wasm object). The bench samples it around a timed scan
 * to prove the hot loop makes zero host calls (only per-invocation SPAN_INFO setup
 * does). Production builds carry neither this symbol nor the atomic. */
#ifdef HL_WASM_HOST_CALL_COUNTER
uint64_t hl_cap_wasm_host_call_count(void);
#endif

/**
 * Call a WASM compute module.
 *
 * Loads module on first call (lazy). Creates a fresh instance per call
 * with isolated linear memory. Enforces gas metering and size limits.
 *
 * @param cache       Module cache (must be initialized)
 * @param name        Module name (e.g. "score" -> compute/score.wasm)
 * @param input       Input bytes to pass to hull_process
 * @param input_len   Input byte length
 * @param output      Output: caller-freed buffer with result bytes
 * @param output_len  Output: number of bytes written
 * @param opts        Call options (NULL for defaults)
 * @param callback_fn Optional callback for CALLBACK opcode (NULL = disabled)
 * @param callback_ctx User data passed to callback_fn
 * @param app_vfs     App VFS for module loading
 * @param app_dir     App directory for filesystem fallback
 * @param alloc       Allocator for the output buffer (NULL = raw malloc)
 * @param err_msg     Output: static error string on failure
 * @return 0 on success, negative error code on failure
 */
int hl_cap_wasm_call(HlWasmCache *cache, const char *name,
                     const void *input, size_t input_len,
                     void **output, size_t *output_len,
                     const HlWasmCallOpts *opts,
                     HlWasmCallbackFn callback_fn, void *callback_ctx,
                     const struct HlVfs *app_vfs, const char *app_dir,
                     HlAllocator *alloc, const char **err_msg);

/**
 * Call a WASM compute module, returning output as an HlWasmBuffer.
 *
 * Same as hl_cap_wasm_call but returns zero-copy HlWasmBuffer instead of
 * malloc'd bytes. When the instance is poolable (success && heap <= threshold),
 * the buffer holds the instance checked out (WASM kind). Otherwise, output is
 * copied to an OWNED buffer and the instance is released immediately.
 *
 * Caller must call hl_wasm_buffer_destroy() on the returned buffer.
 */
int hl_cap_wasm_call_buf(HlWasmCache *cache, const char *name,
                         const void *input, size_t input_len,
                         struct HlWasmBuffer **output_buf,
                         const HlWasmCallOpts *opts,
                         HlWasmCallbackFn callback_fn, void *callback_ctx,
                         const struct HlVfs *app_vfs, const char *app_dir,
                         HlAllocator *alloc, const char **err_msg);

/**
 * Drain all pooled instances for a module (detaching the chain from each).
 * Caller must hold mod->mutex.
 */
void hl_wasm_pool_drain(HlWasmModule *mod);

/**
 * Return an instance to the pool, or destroy it (detaching the module chain
 * first). Pooled only on success, a small heap, a free slot and a chain
 * generation that is still current.
 * Exported for use by wasm_buffer.c when destroying WASM-backed buffers.
 */
void hl_wasm_pool_release(HlWasmCache *cache, HlWasmModule *mod,
                          void *inst, void *exec_env, void *process_fn,
                          uint32_t heap_size, uint32_t stack_size,
                          int success, HlWasmChainRef chain);

/*
 * Live-instance accounting (audit 10 / 12): every instance held outside the
 * pool - a compute.instance, or a pooled instance a zero-copy WasmBuffer keeps
 * checked out (HL_WASM_BUF_WASM) - reserves a slot and its bytes: a
 * compute.instance hl_wasm_instance_reservation (heap + capped growth +
 * stack), a zero-copy checkout its measured linear memory + stack (audit 15
 * follow-up: memory.grow is counted, not only the heap it started with).
 * At most max_live_instances (0 = HL_WASM_MAX_LIVE_INSTANCES) and
 * HL_WASM_MAX_LIVE_INSTANCE_BYTES between them (the byte budget never refuses
 * the first). reserve returns 0, or -1 past either bound. Thread-safe
 * (pool_mutex).
 */
int  hl_wasm_live_instance_reserve(HlWasmCache *cache, uint64_t bytes);
void hl_wasm_live_instance_release(HlWasmCache *cache, uint64_t bytes);

/* ── Persistent instance API ───────────────────────────────────────── */

/* Linear memory a persistent instance may add with memory.grow past where it
 * starts (audit 15 follow-up): its heap_size, in whole 64 KiB wasm pages. The
 * instance is instantiated with its maximum capped there, so a grow past it
 * returns -1 in the guest. */
#define HL_WASM_PAGE_BYTES 65536u
static inline uint64_t hl_wasm_grow_pages(uint32_t heap_size)
{
    return ((uint64_t)heap_size + HL_WASM_PAGE_BYTES - 1) / HL_WASM_PAGE_BYTES;
}

/* Bytes a persistent instance reserves against the live-instance budget: its
 * app heap, the growth it is allowed (hl_wasm_grow_pages) and its exec-env
 * stack. The module's own declared initial memory is not counted (fixed by
 * the signed module, as for a pooled instance). */
static inline uint64_t hl_wasm_instance_reservation(uint32_t heap_size,
                                                    uint32_t stack_size)
{
    return (uint64_t)heap_size + hl_wasm_grow_pages(heap_size) * HL_WASM_PAGE_BYTES
         + (uint64_t)stack_size;
}

/* Instruction-budget units the bindings charge before compute.instance()
 * (audit 10): one per 64 bytes of the instance's reservation - the rate Lua
 * charges VM allocation at. One binding call zeroed up to the heap ceiling. */
static inline uint64_t hl_wasm_instance_units(const HlWasmCallOpts *o)
{
    uint32_t heap  = (o && o->heap_size)  ? o->heap_size  : HL_WASM_DEFAULT_HEAP;
    uint32_t stack = (o && o->stack_size) ? o->stack_size : HL_WASM_DEFAULT_STACK;
    return hl_wasm_instance_reservation(heap, stack) / 64;
}

/**
 * Create a persistent WASM instance. Not pooled - exclusively owned by caller.
 * Linear memory is preserved across calls. Caller must destroy when done.
 * At most HL_WASM_MAX_LIVE_INSTANCES live per cache, reserving at most
 * HL_WASM_MAX_LIVE_INSTANCE_BYTES of hl_wasm_instance_reservation between
 * them (the first is never refused for its size); past either, NULL with
 * "too_many_instances". Its linear memory can grow at most
 * hl_wasm_grow_pages(heap_size) pages past where it starts (memory.grow past
 * that returns -1 in the guest).
 *
 * @param cache    Module cache (must be initialized)
 * @param name     Module name (e.g. "model" -> compute/model.wasm)
 * @param opts     Instance options (heap, stack, default gas) - NULL for defaults
 * @param app_vfs  App VFS for module loading
 * @param app_dir  App directory for filesystem fallback
 * @param alloc    Allocator (NULL = raw malloc)
 * @param err_msg  Output: static error string on failure
 * @return New instance, or NULL on error
 */
HlWasmInstance *hl_cap_wasm_instance_create(HlWasmCache *cache,
                                             const char *name,
                                             const HlWasmCallOpts *opts,
                                             const struct HlVfs *app_vfs,
                                             const char *app_dir,
                                             HlAllocator *alloc,
                                             const char **err_msg);

/**
 * Call hull_process on a persistent instance.
 * Gas resets per call. I/O is allocated/freed in linear memory per call
 * but the instance (globals, heap, data segments) persists.
 *
 * @param inst       Persistent instance
 * @param input      Input bytes
 * @param input_len  Input length
 * @param output     Output: caller-freed buffer
 * @param output_len Output: bytes written
 * @param opts       Per-call overrides (gas, max_input, max_output) - NULL for instance defaults
 * @param cb_fn      Optional callback
 * @param cb_ctx     Callback context
 * @param alloc      Allocator for the output buffer (NULL = raw malloc)
 * @param err_msg    Output: static error string on failure
 * @return 0 on success, negative error code on failure
 */
int hl_cap_wasm_instance_call(HlWasmInstance *inst,
                               const void *input, size_t input_len,
                               void **output, size_t *output_len,
                               const HlWasmCallOpts *opts,
                               HlWasmCallbackFn cb_fn, void *cb_ctx,
                               HlAllocator *alloc, const char **err_msg);

/**
 * Call hull_process on a persistent instance, returning HlWasmBuffer.
 * Always returns OWNED buffer (instance is persistent, not checked out).
 */
int hl_cap_wasm_instance_call_buf(HlWasmInstance *inst,
                                   const void *input, size_t input_len,
                                   struct HlWasmBuffer **output_buf,
                                   const HlWasmCallOpts *opts,
                                   HlWasmCallbackFn cb_fn, void *cb_ctx,
                                   HlAllocator *alloc, const char **err_msg);

/**
 * Async-worker variants of the two calls above. Identical semantics EXCEPT the
 * busy REJECT is bypassed: the async submission (compute.async / inst.async:call)
 * set pi->busy = 1 to reserve the instance BEFORE the worker runs, so the worker
 * -- which owns that reservation -- must not reject itself. done_fn/cancel_fn
 * clear busy exactly once. Only worker_wasm.c should call these; synchronous
 * callers must use the checking variants above so an in-flight async is rejected.
 */
int hl_cap_wasm_instance_call_async(HlWasmInstance *inst,
                                     const void *input, size_t input_len,
                                     void **output, size_t *output_len,
                                     const HlWasmCallOpts *opts,
                                     HlWasmCallbackFn cb_fn, void *cb_ctx,
                                     HlAllocator *alloc, const char **err_msg);
int hl_cap_wasm_instance_call_buf_async(HlWasmInstance *inst,
                                         const void *input, size_t input_len,
                                         struct HlWasmBuffer **output_buf,
                                         const HlWasmCallOpts *opts,
                                         HlWasmCallbackFn cb_fn, void *cb_ctx,
                                         HlAllocator *alloc, const char **err_msg);

/**
 * Destroy a persistent instance. NULL-safe, idempotent (closed flag).
 * If busy (async in-flight), logs a warning and does not destroy.
 */
void hl_cap_wasm_instance_destroy(HlWasmInstance *inst);

/* An async call on `pi` finished (event-loop thread): drop the busy
 * reservation and, if the instance was closed meanwhile, destroy it now. */
void hl_cap_wasm_instance_release_busy(HlWasmInstance *pi);

/* ── Shared data API ──────────────────────────────────────────────── */

/**
 * Load a named data segment for a module.
 *
 * segment_name=NULL + data=NULL: remove all segments for module.
 * segment_name!=NULL + data=NULL: remove that segment.
 * segment_name!=NULL + data!=NULL: add/replace that segment.
 *
 * pre_alloc non-NULL: zero-copy (caller owns backing memory, e.g. mmap'd).
 * Drains instance pool on any change.
 *
 * @return 0 on success, -1 on error
 */
int hl_cap_wasm_data_load(HlWasmCache *cache, const char *module_name,
                           const char *segment_name,
                           const void *data, size_t data_len,
                           void *pre_alloc,
                           const struct HlVfs *app_vfs, const char *app_dir,
                           const char **err_msg);

/*
 * hl_cap_wasm_data_load, for zero-copy data the caller pinned (a MappedBuffer
 * borrow): the call takes ownership of `pin`. It is kept for as long as a
 * segment uses the caller's memory directly and released through
 * `pin_release` once that segment's descriptor is destroyed - or released
 * before returning, when the data was copied or the load failed.
 */
int hl_cap_wasm_data_load_pinned(HlWasmCache *cache, const char *module_name,
                           const char *segment_name,
                           const void *data, size_t data_len,
                           void *pre_alloc,
                           const struct HlVfs *app_vfs, const char *app_dir,
                           const char **err_msg,
                                  void *pin, void (*pin_release)(void *));

/* ── Streaming I/O context ─────────────────────────────────────────── */

/**
 * Set stream metadata on the thread-local host_call context.
 * Must be called just before hl_cap_wasm_instance_call(); the fields
 * survive through the call because instance_call only overwrites
 * fn/ctx/shared_data (it does NOT zero-initialize the struct).
 */
void hl_cap_wasm_set_stream_ctx(uint32_t flags, uint32_t chunk_index);

/**
 * Clear stream metadata after a call completes.
 */
void hl_cap_wasm_clear_stream_ctx(void);

/**
 * Escape a guest's HL_WASM_OP_LOG message for the log (audit 26): CR / LF
 * become the two characters \r / \n, every other C0 control (NUL included)
 * and DEL become \xNN, so a guest cannot write a log line of its own; so do
 * the C1 controls (C2 80-9F, each byte) and any stray byte 0x80-0x9F outside
 * a valid UTF-8 sequence (audit 42, hl_term_high_unit). The
 * output is NUL-terminated and truncated (ending "...") to fit @p outsz.
 * Returns the bytes written, excluding the NUL.
 */
size_t hl_cap_wasm_log_escape(const char *msg, size_t len,
                              char *out, size_t outsz);

#endif /* HL_ENABLE_WASM */
#endif /* HL_CAP_WASM_H */
