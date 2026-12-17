/*
 * posture.h - the process's security posture, read back from the kernel,
 * and the fail-closed `hardened` profile (M3; docs/design/security_receipt.md).
 *
 * A posture is a fixed table of mechanisms. Each entry says whether this
 * binary carries the mechanism (compiled_in), whether the host can provide it
 * (supported) and whether it is in effect on this process (activated) - each
 * 1, 0 or -1 (unknown / not observed). Activation is OBSERVED wherever the
 * kernel can report it (hl_posture_observe); the sandbox fills its own
 * entries from what phase 2 applied (hl_sandbox_posture in sandbox.h), and
 * the runner notes what only it knows (hl_posture_note_*).
 *
 * The admission decision (hl_posture_admit) is a pure function of the table,
 * the profile and the platform: unit-tested on synthetic tables.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_POSTURE_H
#define HL_POSTURE_H

#include <stddef.h>

typedef enum HlPostureId {
    HL_PM_SANDBOX_KERNEL = 0,  /* Landlock (+ threads synced) / Seatbelt */
    HL_PM_SANDBOX_NET,         /* TCP bind + connect refused unless granted */
    HL_PM_SANDBOX_SCOPES,      /* Landlock abstract-unix + signal scopes */
    HL_PM_SECCOMP,             /* mode 2, every thread */
    HL_PM_NO_NEW_PRIVS,
    HL_PM_DUMPABLE,            /* activated = the process is NOT dumpable */
    HL_PM_CORE_LIMIT,          /* activated = RLIMIT_CORE hard limit 0 */
    HL_PM_MDWE,                /* PR_MDWE_REFUSE_EXEC_GAIN */
    HL_PM_POLICY_SEALED,       /* manifest arena sealed read-only */
    HL_PM_POLICY_MSEAL,        /* sealed with mseal(2) (M4; not implemented) */
    HL_PM_BIN_PIE,
    HL_PM_BIN_RELRO,
    HL_PM_BIN_BIND_NOW,
    HL_PM_BIN_NX_STACK,
    HL_PM_BIN_CET,             /* x86_64: GNU property IBT + SHSTK */
    HL_PM_BIN_BTI,             /* aarch64: GNU property BTI (+PAC noted) */
    HL_PM_SHSTK_ACTIVE,        /* x86_64: shadow stack enabled by the libc */
    HL_PM_BTI_ACTIVE,          /* aarch64: text mapped with PROT_BTI */
    HL_PM_VENDOR_HARDENED,     /* vendored TUs built with the hardening set */
    HL_PM_SIGNATURE,           /* --verify-sig passed */
    HL_PM_MACOS_HARDENED_RUNTIME,
    HL_PM_COUNT
} HlPostureId;

typedef struct HlPostureMech {
    signed char compiled_in;   /* 1, 0, -1 = unknown */
    signed char supported;
    signed char activated;
    char        detail[72];
} HlPostureMech;

typedef enum HlPosturePlatform {
    HL_PP_LINUX_X86_64 = 0,
    HL_PP_LINUX_AARCH64,
    HL_PP_LINUX_OTHER,
    HL_PP_MACOS,
    HL_PP_COSMO,               /* a cosmo APE, on any host */
    HL_PP_OTHER
} HlPosturePlatform;

typedef struct HlPosture {
    HlPostureMech     m[HL_PM_COUNT];
    HlPosturePlatform platform;
    int               in_process;   /* 1 = the runner's own process */
    char              binary_sha256[65];   /* "" = not computed */
    /* Step 1's descriptors (-1 = none): /proc/self/status, the other
     * threads' status files, /proc/self/smaps. */
    int               fd_status;
    int               fd_smaps;
    int               fd_tasks[32];
    int               ntasks;
    int               tasks_truncated;
} HlPosture;

typedef enum HlSecurityProfile {
    HL_PROFILE_DEFAULT  = 0,   /* report only */
    HL_PROFILE_HARDENED = 1    /* fail closed on any required mechanism */
} HlSecurityProfile;

/* The requirement set `hardened` names. A milestone that adds a mechanism to
 * it bumps this; the receipt records the version it was evaluated against. */
#define HL_PROFILE_HARDENED_VERSION 1

#define HL_POSTURE_RECEIPT_VERSION 1

/* Stable wire name of a mechanism ("sandbox.kernel", ...). */
const char *hl_posture_name(HlPostureId id);

/* macOS: 1 when the process runs under the Hardened Runtime (code-signing
 * flag CS_RUNTIME, 0x10000), 0 when not, -1 when csops cannot say; 0 on every
 * other host. The one predicate for it: the receipt and the sandbox's W^X
 * check both ask here. (CS_HARD, 0x100, is set by `codesign -o hard` without
 * the runtime, so it cannot stand in for it.) */
int hl_posture_macos_hardened_runtime(void);

/* Platform of this build (compile time; a cosmo APE is HL_PP_COSMO). */
HlPosturePlatform hl_posture_platform(void);
const char *hl_posture_platform_name(HlPosturePlatform p);

/* Every entry unknown, the platform set. */
void hl_posture_init(HlPosture *p);

/* Step 1, BEFORE phase 2 (phase 2 grants no /proc and its seccomp filter
 * refuses the prctl reads): the binary's properties (program headers, GNU
 * property note, Mach-O flags), the process facts nothing can raise once
 * phase 1 holds (dumpable, the core limit), and - with @p in_process - open
 * descriptors on /proc/self/status, every existing thread's status and the
 * memory map, kept for step 2. @p want_hash also hashes the executable.
 * Never fails: what cannot be read stays unknown (-1). */
void hl_posture_prepare(HlPosture *p, int in_process, int want_hash);

/* Step 2, AFTER phase 2: re-read the descriptors step 1 opened (pread at 0
 * regenerates a /proc file), so NoNewPrivs, Seccomp, the shadow-stack and
 * BTI state are what the kernel reports now; fold in the hl_posture_note_*
 * notes; close the descriptors. Without step 1's descriptors (doctor) the
 * process entries stay unknown. */
void hl_posture_observe(HlPosture *p);

/* Close step 1's descriptors without observing (a runner that failed in
 * between). Safe to call twice. */
void hl_posture_release(HlPosture *p);

/* Set one entry. A NULL @p detail leaves the detail as it was. */
void hl_posture_set(HlPosture *p, HlPostureId id, int compiled_in,
                    int supported, int activated, const char *detail);

/* What only the runner knows, noted as it happens (process-wide; folded into
 * the table by hl_posture_observe). */
void hl_posture_note_sealed(void);      /* sh_seal_arena_seal of the policy succeeded */
/* --verify-sig: startup + signed policy passed. @p platform_verified is 0
 * under --no-verify-platform: the app layer only, which `hardened` does not
 * accept (it asks for a signed release). */
void hl_posture_note_signature(int platform_verified);

/* 1 when @p id can exist on @p plat at all (seccomp is Linux's, the
 * Hardened Runtime macOS's, CET x86_64's, ...). The log and the receipt
 * report only what applies; the receipt marks the rest "applies": false. */
int hl_posture_applies(HlPosturePlatform plat, HlPostureId id);

/* 1 when @p prof requires @p id on @p plat. Pure. MDWE is required only where
 * the kernel supports it, which hl_posture_admit decides from the table. */
int hl_posture_required(HlSecurityProfile prof, HlPosturePlatform plat,
                        HlPostureId id);

/* 1 when @p plat can ever meet `hardened` (a cosmo APE and other hosts never
 * can). Pure. */
int hl_posture_platform_eligible(HlPosturePlatform plat);

/* Admission: 1 when every mechanism @p prof requires is activated (MDWE: or
 * unsupported by the kernel). Writes the missing ids to @p missing (up to
 * @p max) and their count to @p nmissing. The default profile always admits.
 * A platform that is not eligible fails `hardened` with no missing ids.
 * Pure. */
int hl_posture_admit(const HlPosture *p, HlSecurityProfile prof,
                     HlPostureId *missing, int max, int *nmissing);

/* "default" / "hardened" -> profile; -1 on any other value. */
int hl_security_profile_parse(const char *s, HlSecurityProfile *out);
const char *hl_security_profile_name(HlSecurityProfile prof);

/* The profile in force: @p flag (the --security-profile value, NULL when not
 * given) else HULL_SECURITY_PROFILE, else default. -1 (logged) on a value
 * that is neither. */
int hl_security_profile_resolve(const char *flag, HlSecurityProfile *out);

/* Refuse, at argument parsing, what contradicts @p prof: under `hardened`,
 * --no-sandbox, --allow-degraded-sandbox, --allow-core-dumps, and a build
 * that can never be eligible (a cosmo APE). Logs and returns -1; 0 when the
 * runner may go on (and must then require the kernel sandbox). */
int hl_security_profile_check(HlSecurityProfile prof, int no_sandbox,
                              int allow_degraded, int allow_core_dumps);

/* Parse the --security-receipt-fd value: a decimal descriptor that is open
 * for writing. 0 / -1 (logged). */
int hl_posture_receipt_fd_parse(const char *s, int *out);

/* The canonical receipt (docs/design/security_receipt.md), one JSON object
 * with no trailing newline. Returns the length written, or -1 when @p cap is
 * too small. */
int hl_posture_json(const HlPosture *p, HlSecurityProfile prof,
                    char *buf, size_t cap);

/* One INFO line naming every mechanism's state and, under the default
 * profile, what `hardened` would refuse. */
void hl_posture_log(const HlPosture *p, HlSecurityProfile prof);

/* Write the receipt and a newline to @p fd (a descriptor the operator
 * passed). 0 / -1. */
int hl_posture_write_fd(const HlPosture *p, HlSecurityProfile prof, int fd);

/* The runner's step after phase 2, on a posture step 1 prepared and the
 * sandbox filled (hl_sandbox_posture): observe, log, write the receipt to
 * @p receipt_fd (>= 0) and admit. Under `hardened` a refusal logs one ERROR
 * per missing mechanism and returns -1: the caller must not serve or run
 * app.main. A receipt that cannot be written is also -1 (the operator asked
 * for it). */
int hl_posture_admit_or_refuse(HlPosture *p, HlSecurityProfile prof,
                               int receipt_fd);

#endif /* HL_POSTURE_H */
