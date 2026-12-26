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

# analyse FILE: one line per __get_tls_* function: "<name> preserves" or
# "<name> clobbers <reason>".
analyse() {
    "$od" -d --no-show-raw-insn "$1" | awk '
    function hexv(s,   i, c, v) { v = 0; s = tolower(s)
        for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", substr(s, i, 1)); if (!c) return -1; v = v * 16 + c - 1 }
        return v }
    function writes_flags(m) {
        return m ~ /^(test|cmp|add|sub|and|or|xor|inc|dec|neg|adc|sbb|sh[lr]|sa[lr]|ro[lr]|rc[lr]|bt|imul|mul|idiv|div|sahf|cmpxchg|xadd|lzcnt|tzcnt|popcnt|bs[fr]|clc|stc|cmc|cld|std|u?comis|aa[adms]|da[as]|scas|cmps|bextr|blsi|blsr|blsmsk|adcx|adox|ptest|vptest|kortest|ktest)/ }
    function finish(   q, qh, d, i, m, why, nx, t) {
        if (fn == "") return
        why = ""
        qh = 1; q = 1; Q[1] = 0; D[0] = 0
        while (qh <= q && why == "") {
            i = Q[qh++]; d = D[i]
            m = M[i]
            if (m ~ /^pushf/) d++
            else if (m ~ /^popf/) { d--; if (d < 0) why = "popf without pushf at " A[i] }
            else if (d == 0 && writes_flags(m)) why = m " at " A[i] " with no pushf open"
            else if (d == 0 && m ~ /^call/) why = "call at " A[i] " with no pushf open"
            if (why != "") break
            if (m ~ /^ret/) { if (d != 0) why = "ret at " A[i] " with " d " pushf open"; continue }
            nx = ""
            if (m ~ /^j/) {
                t = T[i]
                if (!(t in IDX)) { why = "jump out of the function at " A[i]; break }
                nx = IDX[t]
                if (nx in D) { if (D[nx] != d) why = "depth conflict at " A[nx] } else { D[nx] = d; Q[++q] = nx }
                if (m ~ /^jmp/) continue
            }
            if (why != "") break
            if (i + 1 > n) { why = "falls off the end after " A[i]; break }
            nx = i + 1
            if (nx in D) { if (D[nx] != d) why = "depth conflict at " A[nx] } else { D[nx] = d; Q[++q] = nx }
        }
        print fn, (why == "" ? "preserves" : "clobbers " why)
        fn = ""; delete M; delete A; delete T; delete IDX; delete D; delete Q; n = 0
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
        if (m ~ /^j/ && w[2] ~ /^[0-9a-f]+$/) T[n] = hexv(w[2]); else if (m ~ /^j/) T[n] = -1
        next }
    /^$/ { finish() }
    END { finish() }'
}

mode=${1:-}
case $mode in
image)
    img=${2:?usage: check_cosmo_tls_flags.sh image IMAGE}
    need "$od"
    [ -f "$img" ] || { echo "check_cosmo_tls_flags: $img: no such file" >&2; exit 2; }
    out=$(analyse "$img")
    if [ -z "$out" ]; then
        echo "check_cosmo_tls_flags: $img defines no __get_tls_* helpers (pre-5.x toolchain): ok"
        exit 0
    fi
    bad=$(printf '%s\n' "$out" | grep ' clobbers ' || true)
    count=$(printf '%s\n' "$out" | wc -l | tr -d ' ')
    if [ -n "$bad" ]; then
        echo "check_cosmo_tls_flags: FAIL: $img links TLS helpers that do not preserve EFLAGS:" >&2
        printf '%s\n' "$bad" | sed 's/^/  /' >&2
        echo "  (jart/cosmopolitan#1558; Hull's override is src/hull/shared/cosmo_tls_flags.c -" >&2
        echo "   was it compiled with HL_COSMO_TLS_HELPERS and linked ahead of libcosmo?)" >&2
        exit 1
    fi
    echo "check_cosmo_tls_flags: $img: all $count __get_tls_* helpers preserve EFLAGS: ok"
    ;;
upstream)
    lib=${2:?usage: check_cosmo_tls_flags.sh upstream LIBCOSMO_A}
    need "$od"; need "$nm"; need "$ar"
    [ -f "$lib" ] || { echo "check_cosmo_tls_flags: $lib: no such file" >&2; exit 2; }
    # The members that DEFINE the helpers, by symbol: whatever upstream names them.
    members=$("$nm" -A "$lib" 2>/dev/null | awk '$(NF-1) == "T" && $NF ~ /^__get_tls_r[a-z0-9]+$/ { split($1, p, ":"); print p[2] }' | sort -u)
    if [ -z "$members" ]; then
        if [ -x "$(dirname "$lib")/../../bin/tlscc" ]; then
            echo "check_cosmo_tls_flags: upstream: UNKNOWN: $lib defines no __get_tls_* helper but the toolchain has tlscc" >&2
            exit 2
        fi
        echo "check_cosmo_tls_flags: upstream: $lib defines no __get_tls_* helpers and the toolchain has no tlscc:" \
             "TLS loads are not rewritten, so the override is unneeded"
        exit 0
    fi
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/tlsup.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    out=""
    for m in $members; do
        (cd "$tmp" && "$ar" x "$lib" "$m") || { echo "check_cosmo_tls_flags: upstream: cannot extract $m" >&2; exit 2; }
        out="$out$(analyse "$tmp/$m" | sed "s|^|$m: |")
"
    done
    out=$(printf '%s' "$out" | sed '/^$/d')
    total=$(printf '%s\n' "$out" | wc -l | tr -d ' ')
    nbad=$(printf '%s\n' "$out" | grep -c ' clobbers ' || true)
    echo "check_cosmo_tls_flags: upstream helpers in $(basename "$lib") ($members):"
    printf '%s\n' "$out" | sed 's/^/  /'
    if [ "$nbad" -gt 0 ]; then
        echo "check_cosmo_tls_flags: upstream: $nbad of $total __get_tls_* helpers still clobber EFLAGS (jart/cosmopolitan#1558 open): keep the override"
    else
        echo "check_cosmo_tls_flags: upstream: NOTE: all $total of the toolchain's __get_tls_* helpers preserve EFLAGS."
        echo "  The override can go once the toolchain-only repro also passes on Windows"
        echo "  (tests/cosmo/tls_flags_repro, cosmocc-windows-e2e.yml)."
    fi
    ;;
selftest)
    dir=${2:?usage: check_cosmo_tls_flags.sh selftest FIXTURE_DIR}
    need "$od"
    as=${AS:-x86_64-linux-cosmo-as}
    need "$as"
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/tlsst.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    fails=0; ran=0
    for s in "$dir"/*.s; do
        b=$(basename "$s" .s)
        "$as" -o "$tmp/$b.o" "$s"
        v=$(analyse "$tmp/$b.o")
        ran=$((ran + 1))
        case "$b:$v" in
            preserve_*:*" preserves") printf '  ok    %-22s %s\n' "$b" "$v" ;;
            clobber_*:*" clobbers "*) printf '  ok    %-22s %s\n' "$b" "$v" ;;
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
