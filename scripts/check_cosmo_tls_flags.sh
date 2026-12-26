#!/bin/sh
# check_cosmo_tls_flags.sh - the jart/cosmopolitan#1558 gate and upstream check.
#
# cosmocc 5.x rewrites x86_64 thread-local loads (`mov %fs:0, %reg`) into
# `call __get_tls_<reg>`. GCC treats the load as leaving EFLAGS alone and may
# keep a comparison's flags live across it, so the helper must preserve them.
# libcosmo 5.1.0's helpers (tlsasm.o) do not, and a branch across one goes the
# wrong way - measured on Windows; on Linux x86-64 the same binary runs
# correctly. Hull links flag-preserving replacements
# (src/hull/shared/cosmo_tls_flags.c).
#
# Usage:
#   check_cosmo_tls_flags.sh image IMAGE
#       GATE. Every __get_tls_<reg> the linked IMAGE (the x86_64 ELF cosmocc
#       leaves beside an APE, <out>.com.dbg, or an object) defines must
#       preserve EFLAGS. An image with no helpers (cosmocc 4.0.2) passes.
#   check_cosmo_tls_flags.sh upstream LIBCOSMO_A
#       REPORT on the toolchain's OWN helpers, independently of Hull's: the
#       archive members defining __get_tls_* are found by symbol and analysed
#       as shipped; Hull's replacement is never read. Exit 0 with a verdict
#       line ("still clobbers EFLAGS" / "preserve EFLAGS"), 2 when the helpers
#       cannot be found or analysed.
#   check_cosmo_tls_flags.sh selftest FIXTURE_DIR
#       Assembles tests/cosmo/tls_flags_fixtures/*.s (preserve_* must pass,
#       unknown_* must be judged unrecognised - the fail-closed cases -
#       clobber_* must fail) and checks the analyser gets every one right.
#
# The analysis follows each helper's control flow from its entry - fall
# through, both arms of a conditional jump, a jmp's target, stopping at ret -
# tracking how many pushf are open at each instruction. A helper preserves
# EFLAGS when, on every path, nothing that writes the flags (or a call, which
# may) runs with no pushf open, and every ret is reached with none open. Two
# paths reaching one instruction at different depths, or a jump out of the
# function, count as clobbering. The verdict errs towards "clobbers", which
# keeps the override.
#
# The behavioural half of the upstream check is tests/cosmo/tls_flags_repro,
# built with the toolchain alone and run on Windows by cosmocc-windows-e2e.yml.
#
# Removal of the override: both upstream signals say fixed - this script's
# `upstream` mode reports the toolchain's helpers preserve EFLAGS, AND the
# toolchain-only repro passes on Windows. See CLAUDE.md "cosmocc 5.x
# workarounds".
#
# OBJDUMP / NM / AR override the binutils (default: the x86_64-linux-cosmo-*
# tools cosmocc ships). SPDX-License-Identifier: AGPL-3.0-or-later
set -eu

od=${OBJDUMP:-x86_64-linux-cosmo-objdump}
nm=${NM:-x86_64-linux-cosmo-nm}
ar=${AR:-x86_64-linux-cosmo-ar}

need() { command -v "$1" >/dev/null 2>&1 || { echo "check_cosmo_tls_flags: $1 not found (set OBJDUMP / NM / AR)" >&2; exit 2; }; }

# analyse FILE: one line per __get_tls_* function: "<name> preserves",
# "<name> clobbers <reason>" or "<name> unrecognised <reason>".
#
# Fails closed: every instruction must be one the analyser KNOWS - either one
# known to leave EFLAGS alone (moves, lea, push / pop, nop, xchg, cmov / set /
# jcc, which only read them, call / ret / jmp, endbr, sign extensions) or a
# known flag writer. Anything else, an indirect jmp / call, a jump to an
# address that is not an instruction of the function, or an empty function is
# "unrecognised": never a "preserves" verdict, whatever its position.
analyse() {
    "$od" -d --no-show-raw-insn "$1" | awk '
    function hexv(s,   i, c, v) { v = 0; s = tolower(s)
        for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", substr(s, i, 1)); if (!c) return -1; v = v * 16 + c - 1 }
        return v }
    function no_flags(m) {
        return m ~ /^(mov[bwlqd]?|movabs[bwlq]?|movz[bwlq][bwlq]|movzx|movs[bwlq][bwlq]|movsx|movsxd|movdq[au]|movap[sd]|movup[sd]|lea[wlq]?|push[wlq]?|pop[wlq]?|nop[wlq]?|xchg[bwlq]?|cmov[a-z]+|set[a-z]+|ret[wlqn]?|call[lq]?|jmp[lq]?|j[a-z]+|endbr(32|64)|cltq|cqto|cltd|cwtl|cbtw|cwtd|bswap[lq]?)$/ }
    function writes_flags(m) {
        return m ~ /^(test|cmp|add|sub|and|or|xor|inc|dec|neg|adc|sbb|sh[lr]|sa[lr]|ro[lr]|rc[lr]|bt|imul|mul|idiv|div|sahf|cmpxchg|xadd|lzcnt|tzcnt|popcnt|bs[fr]|clc|stc|cmc|cld|std|u?comis|aa[adms]|da[as]|scas|cmps|bextr|blsi|blsr|blsmsk|adcx|adox|ptest|vptest|kortest|ktest)/ }
    function finish(   q, qh, d, i, m, why, nx, t) {
        if (fn == "") return
        why = ""; kind = "clobbers"
        if (n == 0) { print fn, "unrecognised no instructions"; fn = ""; return }
        qh = 1; q = 1; Q[1] = 1; D[1] = 0
        while (qh <= q && why == "") {
            i = Q[qh++]; d = D[i]
            m = M[i]
            if (m ~ /^pushf[wlq]?$/) d++
            else if (m ~ /^popf[wlq]?$/) { d--; if (d < 0) why = "popf without pushf at " A[i] }
            else if (IND[i]) { why = "indirect " m " at " A[i]; kind = "unrecognised" }
            else if (writes_flags(m)) { if (d == 0) why = m " at " A[i] " with no pushf open" }
            else if (!no_flags(m)) { why = "instruction " m " at " A[i]; kind = "unrecognised" }
            else if (d == 0 && m ~ /^call/) why = "call at " A[i] " with no pushf open"
            if (why != "") break
            if (m ~ /^ret/) { if (d != 0) why = "ret at " A[i] " with " d " pushf open"; continue }
            nx = ""
            if (m ~ /^j/) {
                t = T[i]
                if (!(t in IDX)) { why = "jump to " (t < 0 ? "an unparsed target" : "an address outside the function") " at " A[i]; kind = "unrecognised"; break }
                nx = IDX[t]
                if (nx in D) { if (D[nx] != d) why = "depth conflict at " A[nx] } else { D[nx] = d; Q[++q] = nx }
                if (m ~ /^jmp/) continue
            }
            if (why != "") break
            if (i + 1 > n) { why = "falls off the end after " A[i]; kind = "unrecognised"; break }
            nx = i + 1
            if (nx in D) { if (D[nx] != d) why = "depth conflict at " A[nx] } else { D[nx] = d; Q[++q] = nx }
        }
        print fn, (why == "" ? "preserves" : kind " " why)
        fn = ""; delete M; delete A; delete T; delete IDX; delete D; delete Q; delete IND; n = 0
    }
    /^[0-9a-f]+ <[^>]+>:$/ {
        finish(); name = $2; gsub(/[<>:]/, "", name)
        fn = (name ~ /^__get_tls_r[a-z0-9]+$/) ? name : ""
        n = 0; next }
    fn != "" && /^ *[0-9a-f]+:\t/ {
        split($0, p, "\t"); a = p[1]; gsub(/[ :]/, "", a)
        ins = p[length(p)]
        # Drop prefixes so the mnemonic is the instruction itself.
        while (ins ~ /^(lock|rep|repz|repnz|repe|repne|notrack|bnd|data16|cs|ds|ss|es|fs|gs) /) sub(/^[a-z0-9]+ /, "", ins)
        split(ins, w, /[ \t]+/); m = w[1]
        n++; M[n] = m; A[n] = a; IDX[hexv(a)] = n
        IND[n] = (m ~ /^(j|call)/ && w[2] ~ /^\*/) ? 1 : 0
        if (m ~ /^j/ && w[2] ~ /^[0-9a-f]+$/) T[n] = hexv(w[2]); else if (m ~ /^j/) T[n] = -1
        next }
    /^$/ { finish() }
    END { finish() }'
}

# defined FILE: the __get_tls_* helpers FILE defines, by symbol table.
defined() { "$nm" "$1" 2>/dev/null | awk '$(NF-1) ~ /^[Tt]$/ && $NF ~ /^__get_tls_r[a-z0-9]+$/ { print $NF }' | sort -u; }

# A helper the symbol table defines but the disassembly did not show cannot be
# judged, so it is unrecognised (fail closed).
with_coverage() { # FILE, analysis
    printf '%s\n' "$2" | sed '/^$/d'
    for h in $(defined "$1"); do
        printf '%s\n' "$2" | grep -q "^$h " || echo "$h unrecognised defined but not analysed"
    done
}

mode=${1:-}
case $mode in
image)
    img=${2:?usage: check_cosmo_tls_flags.sh image IMAGE}
    need "$od"; need "$nm"
    [ -f "$img" ] || { echo "check_cosmo_tls_flags: $img: no such file" >&2; exit 2; }
    out=$(with_coverage "$img" "$(analyse "$img")")
    if [ -z "$out" ]; then
        echo "check_cosmo_tls_flags: $img defines no __get_tls_* helpers (pre-5.x toolchain): ok"
        exit 0
    fi
    bad=$(printf '%s\n' "$out" | grep -v ' preserves$' || true)
    count=$(printf '%s\n' "$out" | wc -l | tr -d ' ')
    if [ -n "$bad" ]; then
        echo "check_cosmo_tls_flags: FAIL: $img links TLS helpers not shown to preserve EFLAGS:" >&2
        printf '%s\n' "$bad" | sed 's/^/  /' >&2
        echo "  (jart/cosmopolitan#1558; Hull's override is src/hull/shared/cosmo_tls_flags.c -" >&2
        echo "   was it compiled with HL_COSMO_TLS_HELPERS and linked ahead of libcosmo?" >&2
        echo "   An 'unrecognised' helper is one the analyser cannot judge, never a pass.)" >&2
        exit 1
    fi
    echo "check_cosmo_tls_flags: $img: all $count __get_tls_* helpers shown to preserve EFLAGS: ok"
    ;;
upstream)
    lib=${2:?usage: check_cosmo_tls_flags.sh upstream LIBCOSMO_A}
    need "$od"; need "$nm"; need "$ar"
    [ -f "$lib" ] || { echo "check_cosmo_tls_flags: $lib: no such file" >&2; exit 2; }
    # The members that DEFINE the helpers, by symbol: whatever upstream names them.
    members=$("$nm" -A "$lib" 2>/dev/null | awk '$(NF-1) == "T" && $NF ~ /^__get_tls_r[a-z0-9]+$/ { split($1, p, ":"); print p[2] }' | sort -u)
    if [ -z "$members" ]; then
        if [ -x "$(dirname "$lib")/../../bin/tlscc" ]; then
            echo "check_cosmo_tls_flags: upstream: CANNOT ESTABLISH: $lib defines no __get_tls_* helper but the toolchain has tlscc" >&2
            exit 2
        fi
        echo "check_cosmo_tls_flags: upstream: $lib defines no __get_tls_* helpers and the toolchain has no tlscc:" \
             "TLS loads are not rewritten, so there is nothing for the override to replace"
        exit 0
    fi
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/tlsup.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    out=""
    for m in $members; do
        (cd "$tmp" && "$ar" x "$lib" "$m") || { echo "check_cosmo_tls_flags: upstream: cannot extract $m" >&2; exit 2; }
        out="$out$(with_coverage "$tmp/$m" "$(analyse "$tmp/$m")" | sed "s|^|$m: |")
"
    done
    out=$(printf '%s' "$out" | sed '/^$/d')
    total=$(printf '%s\n' "$out" | wc -l | tr -d ' ')
    nclob=$(printf '%s\n' "$out" | grep -c ' clobbers ' || true)
    nunk=$(printf '%s\n' "$out" | grep -c ' unrecognised ' || true)
    npres=$(printf '%s\n' "$out" | grep -c ' preserves$' || true)
    echo "check_cosmo_tls_flags: upstream helpers in $(basename "$lib") ($members):"
    printf '%s\n' "$out" | sed 's/^/  /'
    if [ "$nclob" -gt 0 ]; then
        echo "check_cosmo_tls_flags: upstream: $nclob of $total __get_tls_* helpers still clobber EFLAGS (jart/cosmopolitan#1558 open): keep the override"
    elif [ "$nunk" -gt 0 ]; then
        # Not a "fixed": the helpers changed in a way the analyser does not
        # know, so there is no positive evidence either way.
        echo "check_cosmo_tls_flags: upstream: CANNOT ESTABLISH: $nunk of $total helpers are unrecognised; keep the override and review them by hand" >&2
        exit 2
    elif [ "$npres" -eq "$total" ]; then
        echo "check_cosmo_tls_flags: upstream: NOTE: all $total of the toolchain's __get_tls_* helpers are shown to preserve EFLAGS."
        echo "  That is one of the two signals the override's removal needs; the other is the"
        echo "  toolchain-only repro printing ok on Windows (tests/cosmo/tls_flags_repro, cosmocc-windows-e2e.yml)."
    else
        echo "check_cosmo_tls_flags: upstream: CANNOT ESTABLISH: unexpected analysis output" >&2
        exit 2
    fi
    ;;
selftest)
    dir=${2:?usage: check_cosmo_tls_flags.sh selftest FIXTURE_DIR}
    need "$od"; need "$nm"
    as=${AS:-x86_64-linux-cosmo-as}
    need "$as"
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/tlsst.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    fails=0; ran=0
    for s in "$dir"/*.s; do
        b=$(basename "$s" .s)
        "$as" -o "$tmp/$b.o" "$s"
        v=$(with_coverage "$tmp/$b.o" "$(analyse "$tmp/$b.o")")
        ran=$((ran + 1))
        case "$b:$v" in
            preserve_*:*" preserves") printf '  ok    %-22s %s\n' "$b" "$v" ;;
            clobber_*:*" clobbers "*) printf '  ok    %-22s %s\n' "$b" "$v" ;;
            unknown_*:*" unrecognised "*)
                # The reason must be the one the fixture is built for, so an
                # unrelated "unrecognised" cannot pass it.
                want=$(sed -n 's/^# EXPECT: //p' "$s")
                if [ -n "$want" ] && printf '%s' "$v" | grep -q -- "$want"; then
                    printf '  ok    %-22s %s\n' "$b" "$v"
                else
                    printf '  FAIL  %-22s %s (expected: %s)\n' "$b" "$v" "${want:-<no EXPECT line>}"; fails=$((fails + 1))
                fi ;;
            *) printf '  FAIL  %-22s %s\n' "$b" "${v:-<no helper found>}"; fails=$((fails + 1)) ;;
        esac
    done
    [ "$ran" -gt 0 ] || { echo "check_cosmo_tls_flags: selftest: no fixtures in $dir" >&2; exit 2; }
    [ "$fails" -eq 0 ] || { echo "check_cosmo_tls_flags: selftest: $fails of $ran fixtures misjudged" >&2; exit 1; }
    echo "check_cosmo_tls_flags: selftest: all $ran fixtures judged correctly"
    ;;
*)
    echo "usage: check_cosmo_tls_flags.sh image IMAGE | upstream LIBCOSMO_A | selftest FIXTURE_DIR" >&2
    exit 2
    ;;
esac
