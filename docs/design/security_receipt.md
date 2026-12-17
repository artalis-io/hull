# Security receipt and the `hardened` profile (M3)

Status: implemented in this change. Source: the hardware security assessment,
section G and milestone M3.

## Problem

The assessment's most frequent finding was a protection that was compiled in,
documented or available in hardware, yet not active on the running process:
CET/BTI notes stripped by one unmarked object, Landlock rights left unhandled
on an older ABI, a sandbox applied to the calling thread only. Each was found
by reading source or `/proc`, never reported by Hull. An operator (or Herding
Sparks) could not ask a running Hull what actually took effect, and could not
make Hull refuse to run when it fell short.

## What this adds

1. **A posture record** (`HlPosture`, `include/hull/posture.h`,
   `src/hull/shared/posture.c`). One entry per mechanism, filled as the runner
   starts, read back from the kernel wherever the kernel can say:

   | Field | Meaning |
   |---|---|
   | `compiled_in` | this binary carries the code / the marking |
   | `supported` | the host can provide it (kernel ABI, CPU, OS) |
   | `activated` | **observed** in effect on this process |
   | `detail` | a short qualifier (`abi 10, tsync`, `mode 2, 3 filters`) |

   Observed means read back, not inferred from a call that returned 0:
   `NoNewPrivs` / `Seccomp` / `Seccomp_filters` and `x86_Thread_features`
   from `/proc/self/status` and every thread's status file,
   `PR_GET_DUMPABLE`, `PR_GET_MDWE`, `getrlimit(RLIMIT_CORE)`, the main
   object's program headers and GNU property note (`dl_iterate_phdr`), the
   `bt` VmFlag of the text mapping (aarch64), `sandbox_check(2)` and the
   Mach-O `MH_PIE` flag on macOS. Where only Hull can know (the Landlock
   thread-sync mode, the seal of the policy arena, a `--verify-sig` that
   passed), the runner records it at the point it happened.

   Two steps, because phase 2 grants no `/proc` and phase 1's seccomp filter
   refuses the `prctl` reads (it kills the process on one):
   `hl_posture_prepare` runs just before phase 2 and opens the status files
   of the main thread and of every thread that exists then, keeping the
   descriptors; `hl_posture_observe` runs after phase 2 and re-reads them
   (`pread` at offset 0 regenerates a `/proc` file), then closes them. No
   kernel grant is added for this. The dumpable flag is read back by
   `hl_sandbox_no_core_dumps` right after it sets it (before phase 1), MDWE by
   phase 2 right after it sets it.

   **Which threads the seccomp claim covers.** Exactly the ones it checked:
   every thread step 1 opened that is still alive at step 2, each re-read.
   Step 2 also reads the kernel's own count (`Threads:` in
   `/proc/self/status`) and requires it to equal the number checked. A thread
   started after step 1 - in the window before phase 2, or after it - has no
   status file there, so it makes `seccomp` unverified (not activated), and
   the detail says `1 of 2 threads checked (UNSEEN threads)`; it is never
   silently left out. Admission runs before the runner releases the watchdog
   and the worker pool, so no legitimate thread starts between phase 2 and
   step 2. (Landlock's own coverage of the threads present at phase 2 is
   `hull_unveil_unsynced_threads`, counted by the polyfill at `unveil(NULL,
   NULL)`; `sandbox.kernel` is not activated while it is non-zero.)
   `test_posture` covers both: a filter without TSYNC on a second thread, and
   a TSYNC filter on a thread started after step 1.

2. **A startup record.** After phase 2 every runner logs one INFO line,
   `[security] profile=<p> ...`, naming each mechanism's state, and the
   mechanisms the hardened profile would refuse.

3. **A machine-readable receipt.** `--security-receipt-fd N` writes the
   receipt, one canonical JSON object followed by a newline, to an inherited
   descriptor once admission is decided (written to a descriptor because
   phase 2 grants no path to write it to). `hull doctor --security [--json]`
   prints the same document for the host and binary, without the process
   state only a sandboxed runner has (`activated` is `null` there). Each
   mechanism also carries `applies` (seccomp is Linux's, the Hardened Runtime
   macOS's, CET x86_64's); the log line lists only what applies.

4. **The `hardened` profile.** `--security-profile=hardened` or
   `HULL_SECURITY_PROFILE=hardened`. It implies `--require-kernel-sandbox`
   (so it contradicts `--no-sandbox` and `--allow-degraded-sandbox` at
   argument parsing). After phase 2 the runner evaluates the posture
   (`hl_posture_admit`, a pure function of the record) and, unless every
   required mechanism is activated, logs one ERROR per missing mechanism and
   exits 1 before the first request or `app.main`. The default profile only
   reports.

## Receipt format (version 1)

```json
{"receipt":1,
 "subject":{"hull":"0.31.0","platform":"linux-x86_64","binary_sha256":"..."},
 "profile":{"name":"hardened","version":1,"meets_required":true,"missing":[]},
 "mechanisms":[
   {"name":"sandbox.kernel","compiled_in":true,"supported":true,"activated":true,
    "required":true,"detail":"landlock abi 10, tsync"},
   ...]}
```

`binary_sha256` hashes the running executable (it is what Herding Sparks
compares with the signed release manifest). It is computed only when a
receipt is written or the hardened profile is in force, never on an ordinary
start. The receipt is self-reported: a compromised process can lie about
itself. It is evidence for operators and CI; remote attestation needs a
measured launch, which Herding Sparks owns.

## Profile `hardened`, version 1

Required on Linux (native build):

| Mechanism | Required state |
|---|---|
| `sandbox.kernel` | Landlock activated, ABI >= 6, every pre-existing thread restricted (no unsynced thread) |
| `sandbox.net` | TCP bind and connect handled by Landlock (or granted by the manifest) |
| `seccomp` | mode 2 with at least one filter, on every thread (TSYNC) |
| `no_new_privs` | 1 |
| `dumpable` | 0 |
| `core_limit` | 0 |
| `mdwe` | on, where the kernel supports it (>= 6.3) |
| `policy.sealed` | the manifest arena sealed read-only |
| `binary.pie`, `binary.relro`, `binary.bind_now` | present in the main object |
| `binary.cet_marking` (x86_64) / `binary.bti_marking` (aarch64) | the ELF is MARKED: its GNU property note carries IBT + SHSTK / BTI. This is the marking, read from the binary; whether the CPU and libc then turn the protection on is a different check (`cet.shstk_active` / `bti.active`, reported, not required) |
| `vendor.hardened` | the vendored TUs got `VENDOR_HARDEN` (a build fact, `HL_VENDOR_HARDENED`) |
| `signature` | `--verify-sig` passed for both the app and the platform layer; under `--no-verify-platform` the app layer alone does not count (the profile asks for a signed release) |

Required on macOS: `sandbox.kernel` (Seatbelt, observed with `sandbox_check`),
`core_limit`, `policy.sealed`, `binary.pie`, `vendor.hardened`, `signature`.

**The ARM64 rule, stated plainly.** Version 1 requires the BTI MARKING
(`binary.bti_marking`) and does not require BTI ACTIVATION (`bti.active`).
Two separate checks: the marking is a property of the file the build
produced, the activation one of the CPU, kernel and libc it runs on. The
marking is required because without it activation is impossible on any host,
and the build is the part Hull controls.

Consequence: a binary linked against Ubuntu's crt objects carries no BTI
property (the linker ANDs the notes, and those objects have none). **The
current release `hull-linux-aarch64` (built on `ubuntu-24.04-arm`), and apps it
builds there, cannot run under `hardened`**: startup refuses with
`[security] hardened profile: binary.bti_marking not in effect (ELF not
marked: gnu property bti=0 pac=0)`. It becomes eligible once the release is
linked with marked startup files (M2 closure: Fedora 41's are); no Hull
change is needed for that, and the requirement is not relaxed to fit the
current toolchain. (`pac=0` is the GNU property bit, also an AND over every
object; the binary's PAC code generation is unaffected, see the M2 closure.)
The x86_64 rule is the same: `binary.cet_marking` (IBT + SHSTK in the note)
is required, `cet.shstk_active` is not.

Never eligible: a cosmo APE (its libc sandbox confines the calling thread
only and enforces nothing outside Linux/OpenBSD), Windows, any host without a
kernel sandbox. The runner refuses `hardened` there at argument parsing.

Reported, not required in version 1:

| Mechanism | Why not required yet |
|---|---|
| `cet.shstk_active` / `bti.active` (activation, not the marking) | needs a CPU, kernel and libc that enable it; no qualification host's does (assessment H1) |
| `policy.mseal` | not implemented (M4, N1) |
| `macos.hardened_runtime` | not implemented (M6, N6) |

Each milestone that implements one of these adds it to the required set and
bumps the profile version. The receipt names the version it was evaluated
against, so a consumer can require a minimum.

## Ordering

Evaluation runs after `hl_sandbox_apply` (phase 2) and the manifest seal, in
both runners (`serve.c`, `serve_cli.c`), before the serve loop or `app.main`.
Every observed state is final by then: none of the mechanisms can be turned
on later, and phase 2 removes the means to turn them off.

## Not in scope

The agent endpoint for the receipt (the descriptor serves supervisors), a
manifest field that bakes the profile into a signed binary (a follow-up: the
operator flag is enough for Herding Sparks), and attestation.
