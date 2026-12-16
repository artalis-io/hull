#!/bin/sh
# check_hardening.sh - post-build hardening verifier for Hull binaries.
#
# Inspects an ELF (or Mach-O / APE) binary and reports which compiler/
# linker hardening properties are present. Uses readelf / otool /
# checksec when available; falls back to byte-level header sniffing.
#
# Usage:
#   scripts/check_hardening.sh [BINARY]
#
# Default BINARY is build/hull. Returns 0 if every REQUIRED check
# passes for the target's platform; 1 otherwise. Properties that the
# host platform can't enforce print "skip" and do not affect the
# exit code.
#
# HULL_REQUIRE_CET_BTI=1 (set by CI's build matrix and by the release
# build): the CET / BTI marking is REQUIRED on a Linux ELF - both IBT and
# SHSTK on x86-64; on aarch64 the pac-ret instructions, and the BTI + PAC
# note unless the C library's startup files are unmarked (then it cannot be
# produced; a warning) - instead of a warning. The
# linker ANDs the GNU property note over every input object, so one
# unmarked object (vendored assembly, an object a toolchain built without
# -fcf-protection / -mbranch-protection) drops it silently.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

set -eu

BIN="${1:-build/hull}"

if [ ! -f "$BIN" ]; then
    printf 'error: binary not found: %s\n' "$BIN" >&2
    exit 2
fi

# Identify the file format from magic bytes. APE files start with
# the literal "MZ" + a shell prologue; the script segment is detectable
# by reading the first 8 bytes.
fmt=unknown
magic=$(od -An -c -N4 "$BIN" 2>/dev/null | tr -d ' ' || true)
case "$magic" in
    *177ELF*)   fmt=elf  ;;
    MZ*)        fmt=ape  ;;
    *cffaedfe*|*cefaedfe*|*feedface*|*feedfacf*) fmt=macho ;;
esac

# If `file` is available it's more authoritative.
if command -v file >/dev/null 2>&1; then
    desc=$(file -b "$BIN" 2>/dev/null || true)
    case "$desc" in
        *ELF*)      fmt=elf ;;
        *Mach-O*)   fmt=macho ;;
    esac
fi

printf 'check_hardening.sh: %s (format=%s)\n' "$BIN" "$fmt"
printf -- '----------------------------------------------------------\n'

# Status tracking. Each report() call prints one line and updates
# counters. Required-failure (REQ) flips the exit code.
PASS=0
FAIL=0
SKIP=0
EXIT=0

report() {
    # $1 = result (pass|fail|skip|warn)
    # $2 = check name
    # $3 = detail
    case "$1" in
        pass)   printf '  [PASS] %-26s %s\n' "$2" "$3"; PASS=$((PASS+1)) ;;
        fail)   printf '  [FAIL] %-26s %s\n' "$2" "$3"; FAIL=$((FAIL+1)); EXIT=1 ;;
        skip)   printf '  [SKIP] %-26s %s\n' "$2" "$3"; SKIP=$((SKIP+1)) ;;
        warn)   printf '  [WARN] %-26s %s\n' "$2" "$3"; ;;
    esac
}

# ── ELF inspection ────────────────────────────────────────────────────
check_elf() {
    if ! command -v readelf >/dev/null 2>&1; then
        report skip "readelf"             "tool not available; install binutils to verify"
        return
    fi

    hdr=$(readelf -hd "$BIN" 2>/dev/null || true)
    dyn=$(readelf -d  "$BIN" 2>/dev/null || true)
    seg=$(readelf -lW "$BIN" 2>/dev/null || true)
    syms=$(readelf -s "$BIN" 2>/dev/null || true)
    notes=$(readelf -nW "$BIN" 2>/dev/null || true)

    # PIE: ELF type DYN + DT_FLAGS_1 PIE (or absence of EXEC + presence of
    # PT_PHDR). The canonical signal is "Type: DYN" + a PT_INTERP segment.
    if echo "$hdr" | grep -qE 'Type:[[:space:]]+DYN'; then
        report pass "PIE / ASLR"          "ELF type DYN"
    else
        report fail "PIE / ASLR"          "ELF is not DYN (not position-independent)"
    fi

    # RELRO: PT_GNU_RELRO segment present.
    if echo "$seg" | grep -q 'GNU_RELRO'; then
        report pass "RELRO"               "PT_GNU_RELRO present"
    else
        report fail "RELRO"               "no PT_GNU_RELRO segment"
    fi

    # BIND_NOW: DT_FLAGS contains BIND_NOW, or DT_FLAGS_1 contains NOW.
    if echo "$dyn" | grep -qE 'BIND_NOW|FLAGS_1.* NOW'; then
        report pass "BIND_NOW (full RELRO)" "DT_BIND_NOW / DT_FLAGS_1 NOW set"
    else
        report fail "BIND_NOW (full RELRO)" "missing - partial RELRO only"
    fi

    # Non-executable stack: PT_GNU_STACK with no X flag.
    nx=$(echo "$seg" | awk '/GNU_STACK/ {print $7}')
    if [ -n "$nx" ] && echo "$nx" | grep -qv 'E'; then
        report pass "NX stack"            "PT_GNU_STACK flags = $nx"
    elif echo "$seg" | grep -q 'GNU_STACK'; then
        report fail "NX stack"            "PT_GNU_STACK is executable (flags = $nx)"
    else
        report warn "NX stack"            "no PT_GNU_STACK segment (kernel defaults apply)"
    fi

    # Stack canaries: __stack_chk_fail / __stack_chk_guard referenced.
    if echo "$syms" | grep -qE '__stack_chk_fail|__stack_chk_guard'; then
        report pass "stack canaries"      "__stack_chk_fail referenced"
    else
        report fail "stack canaries"      "no __stack_chk_fail reference found"
    fi

    # FORTIFY_SOURCE: any *_chk symbol presence (strcpy_chk, memcpy_chk…).
    if echo "$syms" | grep -qE '_chk@'; then
        n=$(echo "$syms" | grep -cE '_chk@' || true)
        report pass "_FORTIFY_SOURCE"     "$n fortified libc call(s) linked"
    else
        report warn "_FORTIFY_SOURCE"     "no *_chk symbols (debug build or zero overflowable calls)"
    fi

    # CET: NT_GNU_PROPERTY note with x86 feature 1 IBT AND SHSTK. BTI / PAC:
    # AArch64 feature 1 BTI AND PAC. Missing = a warning, or a failure under
    # HULL_REQUIRE_CET_BTI=1 (see the header).
    if [ "${HULL_REQUIRE_CET_BTI:-0}" = 1 ]; then cfp_miss=fail; else cfp_miss=warn; fi
    x86_feat=$(echo "$notes" | grep -oE 'x86 feature:[^,]*(, (IBT|SHSTK))*' | head -1)
    a64_feat=$(echo "$notes" | grep -oE 'AArch64 feature:[^,]*(, (BTI|PAC|GCS))*' | head -1)
    if uname -m | grep -qE 'x86_64|amd64'; then
        if echo "$x86_feat" | grep -q 'IBT' && echo "$x86_feat" | grep -q 'SHSTK'; then
            report pass "CET (IBT/SHSTK)"     "GNU property note present"
        else
            report "$cfp_miss" "CET (IBT/SHSTK)" "GNU property note lacks IBT + SHSTK ('${x86_feat:-none}'; an object built without -fcf-protection=full?)"
        fi
    else
        report skip "CET (IBT/SHSTK)"     "not an x86_64 build"
    fi
    if uname -m | grep -qE 'aarch64|arm64'; then
        # PAC (pac-ret) needs no note: a function that signs its return
        # address does so whatever the note says, so check the instructions.
        if command -v objdump >/dev/null 2>&1; then
            # A share, not "any": the toolchain's own marked crtbegin carries
            # one, and leaf functions need no signing (hull: ~70%).
            dis=$(objdump -d --no-show-raw-insn "$BIN" 2>/dev/null || true)
            npac=$(printf '%s\n' "$dis" | grep -c 'paciasp' || true)
            nfn=$(printf '%s\n' "$dis" | grep -cE '^[0-9a-f]+ <' || true)
            if [ "${nfn:-0}" -gt 0 ] && [ $((npac * 4)) -ge "$nfn" ]; then
                report pass "PAC (pac-ret)"   "$npac of $nfn functions sign their return address"
            else
                report "$cfp_miss" "PAC (pac-ret)" "only ${npac:-0} of ${nfn:-0} functions sign their return address (built without -mbranch-protection=standard?)"
            fi
        else
            report skip "PAC (pac-ret)"   "objdump not available"
        fi
        # BTI page guarding needs the note, and the linker ANDs it over every
        # input - the C library's startup files included. A distribution
        # whose glibc is built without branch protection (Ubuntu 24.04 arm64:
        # Scrt1.o / crti.o / crtn.o, libc.so, ld.so all unmarked) cannot
        # produce a marked executable, so there the missing note is a warning
        # naming that cause, even under HULL_REQUIRE_CET_BTI=1.
        crt=$(${CC:-cc} -print-file-name=Scrt1.o 2>/dev/null || true)
        crt_marked=1
        if [ -n "$crt" ] && [ -f "$crt" ] && ! readelf -n "$crt" 2>/dev/null | grep -q 'AArch64 feature:.*BTI'; then
            crt_marked=0
        fi
        if echo "$a64_feat" | grep -q 'BTI' && echo "$a64_feat" | grep -q 'PAC'; then
            report pass "BTI / PAC note"  "GNU property note present"
        elif [ "$crt_marked" = 0 ]; then
            report warn "BTI / PAC note"  "absent: the C library's startup files are unmarked ($crt), so no executable linked here can carry it"
        else
            report "$cfp_miss" "BTI / PAC note" "GNU property note lacks BTI + PAC ('${a64_feat:-none}'; an object built without -mbranch-protection=standard?)"
        fi
    fi

    # PT_LOAD permissions: no writable+executable segment.
    if echo "$seg" | awk '/LOAD/ {print $7}' | grep -qE 'WE|RWE'; then
        report fail "W^X"                 "found writable+executable LOAD segment (RWX)"
    else
        report pass "W^X"                 "no writable+executable LOAD segments"
    fi

    # RPATH / RUNPATH: presence of either is a runtime-loader attack surface.
    if echo "$dyn" | grep -qE '\(RPATH\)|\(RUNPATH\)'; then
        report warn "RPATH/RUNPATH"       "binary embeds a runtime library path"
    else
        report pass "RPATH/RUNPATH"       "none embedded"
    fi
}

# ── Mach-O inspection ─────────────────────────────────────────────────
check_macho() {
    if ! command -v otool >/dev/null 2>&1; then
        report skip "otool"               "tool not available"
        return
    fi
    hdr=$(otool -hv "$BIN" 2>/dev/null || true)
    flags=$(echo "$hdr" | awk '/MH_MAGIC/ {ok=1} ok && /[A-Z]+/ {for(i=1;i<=NF;i++) print $i}' | tr '\n' ' ')

    # PIE on Mach-O: MH_PIE flag in the header.
    if echo "$hdr" | grep -q 'PIE'; then
        report pass "PIE / ASLR"          "MH_PIE set"
    else
        report fail "PIE / ASLR"          "MH_PIE not set"
    fi

    # No writable+executable section.
    sect=$(otool -lv "$BIN" 2>/dev/null || true)
    if echo "$sect" | awk '/initprot/ {print $2}' | grep -qE 'rwx'; then
        report fail "W^X"                 "found rwx section"
    else
        report pass "W^X"                 "no rwx sections"
    fi

    # Stack canaries: presence of ___stack_chk_fail or ___stack_chk_guard
    # in the symbol table.
    syms=$(nm "$BIN" 2>/dev/null || true)
    if echo "$syms" | grep -qE '_stack_chk_fail|_stack_chk_guard'; then
        report pass "stack canaries"      "__stack_chk_fail referenced"
    else
        report fail "stack canaries"      "no __stack_chk_fail reference"
    fi

    # Hardened Runtime / code signing - Apple-side runtime hardening.
    # `codesign -dv` reports flags; we just check for its presence.
    if command -v codesign >/dev/null 2>&1; then
        cs=$(codesign -dv --verbose=1 "$BIN" 2>&1 || true)
        if echo "$cs" | grep -q 'flags=.*runtime'; then
            report pass "Hardened Runtime" "codesign reports runtime flag"
        elif echo "$cs" | grep -q 'not signed'; then
            report warn "Hardened Runtime" "binary not codesigned (dev build)"
        else
            report warn "Hardened Runtime" "codesigned but no runtime flag"
        fi
    fi

    # Mach-O doesn't have an analogue of RELRO/BIND_NOW (dyld behaves
    # differently); FORTIFY/CET notes are ELF-only.
    report skip "RELRO"                   "Mach-O (dyld provides equivalent)"
    report skip "_FORTIFY_SOURCE check"   "Mach-O symbol naming differs"
    report skip "CET (IBT/SHSTK)"         "Mach-O does not carry the note"
}

# ── APE (Cosmopolitan) inspection ────────────────────────────────────
check_ape() {
    # APE is a hybrid MZ/ELF/Mach-O file. Most ELF-specific hardening
    # is inapplicable by design - Cosmopolitan has its own portable
    # bootloader. Report what we can and skip the rest with the reason.
    # Not position-independent: the APE image maps at a fixed 0x400000 on
    # Linux, and its PE header has RELOCS_STRIPPED without DYNAMIC_BASE (no
    # image ASLR on Windows). Reported as a skip, not a pass.
    report skip "PIE / ASLR"              "APE - fixed image base (0x400000), no image ASLR"
    report skip "RELRO / BIND_NOW"        "APE - no GNU dynamic linker"
    report skip "stack canaries"          "cosmocc disables by default"
    report skip "_FORTIFY_SOURCE"         "APE - cosmocc does not enable"
    report skip "CET / BTI"               "APE - runs on pre-CET CPUs by design"
    report skip "W^X"                     "APE bootloader handles segment mapping"
}

case "$fmt" in
    elf)    check_elf ;;
    macho)  check_macho ;;
    ape)    check_ape ;;
    *)      printf 'unknown format; cannot verify\n' >&2; exit 2 ;;
esac

# Link-Time Optimisation reporting.  LTO is a compile-time-only
# optimisation: clang ThinLTO leaves no reliable runtime marker in
# the binary (no GNU note, no characteristic symbol), so a post-
# build verifier can't authoritatively detect it.  Report as info
# with the verify-at-build path so users know where to look.
report skip "LTO"                     "no runtime marker; verify build-time via 'make hardening' (HL_ENABLE_LTO=1)"

# CFI (Control-Flow Integrity).  clang -fsanitize=cfi-icall is Linux-
# only (LLVM CFI runtime not on Darwin; gcc has no equivalent;
# cosmocc rejects).  In release (trap) mode there's no runtime
# marker.  In debug (recover) mode the `__ubsan_handle_cfi_check_fail`
# symbol is present (handler invoked when a CFI check fails).
# Trap mode is what ships, so default to skip-with-verify-pointer.
if [ "$fmt" = "elf" ] && command -v readelf >/dev/null 2>&1; then
    if readelf -s "$BIN" 2>/dev/null | grep -qE '__ubsan_handle_cfi_check_fail'; then
        report pass "CFI (cfi-icall)"     "__ubsan_handle_cfi_check_fail referenced (debug build)"
    else
        report skip "CFI (cfi-icall)"     "no runtime marker; verify build-time via 'make hardening' (HL_ENABLE_CFI=1; Linux clang only)"
    fi
else
    report skip "CFI (cfi-icall)"     "no runtime marker; verify build-time via 'make hardening' (HL_ENABLE_CFI=1; Linux clang only)"
fi

printf -- '----------------------------------------------------------\n'
printf 'summary: %d pass, %d fail, %d skip\n' "$PASS" "$FAIL" "$SKIP"

if [ "$EXIT" -ne 0 ]; then
    printf 'verdict: FAIL - required hardening missing\n' >&2
else
    printf 'verdict: OK\n'
fi
exit "$EXIT"
