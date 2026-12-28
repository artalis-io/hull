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
#   check_cosmo_tls_flags.sh image IMAGE REFERENCE
#       GATE. IMAGE (the x86_64 ELF cosmocc leaves beside an APE,
#       <out>.com.dbg) must link exactly Hull's helpers: every __get_tls_<reg>
#       it defines, and hl_cosmo_get_tls_slow, must be instruction for
#       instruction (addresses normalised) the same-named function in
#       REFERENCE, an image linked from tests/cosmo/tls_flags_reference.c and
#       cosmo_tls_flags.c. Identity, not analysis: Hull's slow path saves and
#       calls inside its pushf bracket, which the strict analyser below rightly
#       refuses to judge. Identity alone only shows the image links whatever
#       that file compiles to, so every __get_tls_<reg> must ALSO be bracketed:
#       its first instruction pushfq, no other pushf, and every ret directly
#       after a popfq (a property of the linked code, not of the source). An
#       IMAGE with no helpers (cosmocc 4.0.2) passes.
#   check_cosmo_tls_flags.sh upstream LIBCOSMO_A
#       REPORT on the toolchain's OWN helpers, independently of Hull's: the
#       archive members defining __get_tls_* are found by symbol and analysed
#       as shipped; Hull's replacement is never read. "fixed" (a NOTE, exit 0)
#       only when every helper is shown to preserve EFLAGS; "clobbers" (exit
#       0) when one is shown to; "CHANGED" (exit 3) when none is shown to
#       clobber but some are unrecognised - the shipped helpers no longer have
#       the known broken shape (a fix shaped like Hull's, with a register-saving
#       slow path, lands here), to be reviewed by hand; exit 2 when the
#       analysis cannot run.
#   check_cosmo_tls_flags.sh selftest FIXTURE_DIR
#       Assembles tests/cosmo/tls_flags_fixtures/*.s (preserve_* must be shown
#       to preserve, clobber_* to clobber, unknown_* must be judged
#       unrecognised for the reason on their `# EXPECT:` line) and checks every
#       helper of every fixture is judged as expected.
#
# The analysis (upstream, selftest) follows each helper's control flow from
# its entry - fall through, both arms of a conditional jump, a jmp's target,
# stopping at ret - tracking how many pushf are open at each instruction, and
# FAILS CLOSED:
#  - every instruction must be known: one that leaves EFLAGS alone (moves,
#    lea, push / pop, nop, xchg, cmov / set / jcc, call / ret / jmp, endbr,
#    sign extensions) or a known flag writer; anything else is unrecognised;
#  - with no pushf open, a flag writer clobbers; a call is never followed, so
#    it is unrecognised (a call to a flag-preserving routine is not a clobber);
#  - with a pushf open, nothing may touch what popf will load: a push / pop,
#    a call, a write to memory, or a write to %rsp is unrecognised (only test /
#    cmp / bt may name memory, which they only read);
#  - an indirect jmp / call, a jmp / jcc / call carrying a relocation (its
#    target is not in this disassembly), a jump outside the function, falling
#    off the end, popf with none open, ret with one open, two depths meeting at
#    one instruction, an empty function, or a helper the symbol table defines
#    that the disassembly does not show: unrecognised or clobbers, never
#    preserves.
# "unrecognised" is never evidence: not a pass, not a fix.
#
# The behavioural half of the upstream check is tests/cosmo/tls_flags_repro,
# built with the toolchain alone and run on Windows by cosmocc-windows-e2e.yml.
# Removal of the override needs BOTH positive signals: this script's
# `upstream` mode shows every shipped helper preserving EFLAGS - or reports
# CHANGED and a review by hand shows each unrecognised helper preserving it -
# AND the toolchain-only repro prints ok on Windows (the repro alone is not
# enough).
# See CLAUDE.md "cosmocc 5.x workarounds".
#
# OBJDUMP / NM / AR / AS override the binutils (default: the x86_64-linux-cosmo-*
# tools cosmocc ships). SPDX-License-Identifier: AGPL-3.0-or-later
set -eu

od=${OBJDUMP:-x86_64-linux-cosmo-objdump}
nm=${NM:-x86_64-linux-cosmo-nm}
ar=${AR:-x86_64-linux-cosmo-ar}

need() { command -v "$1" >/dev/null 2>&1 || { echo "check_cosmo_tls_flags: $1 not found (set OBJDUMP / NM / AR / AS)" >&2; exit 2; }; }

HELPER_RE='^__get_tls_[A-Za-z0-9_]+$'

# defined FILE: the __get_tls_* helpers FILE defines (strong or weak).
defined() { "$nm" "$1" 2>/dev/null | awk -v re="$HELPER_RE" 'NF >= 3 && $(NF-1) !~ /^[Uu]$/ && $NF ~ re { print $NF }' | sort -u; }

# analyse FILE: one line per __get_tls_* function: "<name> preserves",
# "<name> clobbers <reason>" or "<name> unrecognised <reason>".
analyse() {
    "$od" -dr --no-show-raw-insn "$1" | awk '
    function hexv(s,   i, c, v) { v = 0; s = tolower(s)
        for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", substr(s, i, 1)); if (!c) return -1; v = v * 16 + c - 1 }
        return v }
    function no_flags(m) {
        return m ~ /^(mov[bwlqd]?|movabs[bwlq]?|movz[bwlq][bwlq]|movzx|movs[bwlq][bwlq]|movsx|movsxd|movdq[au]|movap[sd]|movup[sd]|lea[wlq]?|push[wlq]?|pop[wlq]?|nop[wlq]?|cmov[a-z]+|set[a-z]+|retq?|call[lq]?|jmp[lq]?|j[a-z]+|endbr(32|64)|cltq|cqto|cltd|cwtl|cbtw|cwtd|bswap[lq]?)$/ }
    # Whole mnemonics only (an optional size suffix), as no_flags: a prefix
    # match let the "addr32 call" objdump prints (a 0x67 prefix it does not strip)
    # pass as "add", and "cmp" pass cmpxchg. An unstripped prefix word, or any
    # mnemonic in neither list, is unrecognised.
    function writes_flags(m) {
        return m ~ /^((test|cmp|add|sub|and|or|xor|inc|dec|neg|adc|sbb|shl|shr|sal|sar|rol|ror|rcl|rcr|bt|bts|btr|btc|imul|mul|idiv|div|lzcnt|tzcnt|popcnt|bsf|bsr|adcx|adox|scas|cmps)[bwlq]?|(bextr|blsi|blsr|blsmsk)[lq]?|(kortest|ktest)[bwdq]|sahf|clc|stc|cmc|cld|std|u?comis[sd]|aa[adms]|da[as]|v?ptest)$/ }
    function read_only(m) { return m ~ /^(test|cmp|bt)[bwlq]?$/ }
    # The operands that are written: the last one (AT&T), both for xchg.
    function dests(ops, m,   i, c, lvl, last, first, k) {
        lvl = 0; k = 0; last = 1; first = ""
        for (i = 1; i <= length(ops); i++) { c = substr(ops, i, 1)
            if (c == "(") lvl++; else if (c == ")") lvl--
            else if (c == "," && lvl == 0) { k++; if (k == 1) first = substr(ops, 1, i - 1); last = i + 1 } }
        D1 = substr(ops, last); D2 = (m ~ /^xchg/ && k > 0) ? first : ""
    }
    # A memory destination in any spelling (base / index, absolute, segment
    # relative) or %rsp. xchg / xadd / cmpxchg, which also write their source,
    # are not in the accepted set at all (an independent review used
    # `xaddq %rsp,%rax` to move the stack unseen).
    function touches_frame(d) { return d ~ /\(/ || d ~ /^%(rsp|esp|sp|spl)$/ || d ~ /^(%[a-z]s:)?-?(0x)?[0-9a-f]+$/ || d ~ /^%[a-z]s:/ }
    function finish(   q, qh, d, i, m, why, nx, t) {
        if (fn == "") return
        why = ""; kind = "clobbers"
        if (n == 0) { print fn, "unrecognised no instructions"; fn = ""; return }
        qh = 1; q = 1; Q[1] = 1; DEP[1] = 0
        while (qh <= q && why == "") {
            i = Q[qh++]; d = DEP[i]
            m = M[i]
            # Depth counts 8-byte saves, so only the 64-bit forms (objdump
            # prints pushf / popf, or with a q) open and close a bracket: a
            # 2-byte pushfw / popfw mixed with them balances the stack while
            # popf loads the wrong bytes into EFLAGS.
            if (m ~ /^(pushf|popf)[wl]$/) { why = "16/32-bit " m " at " A[i] " (the bracket depth counts 8-byte saves)"; kind = "unrecognised" }
            else if (m ~ /^pushfq?$/) d++
            else if (m ~ /^popfq?$/) { d--; if (d < 0) why = "popf without pushf at " A[i] }
            else if (IND[i]) { why = "indirect " m " at " A[i]; kind = "unrecognised" }
            else if (m ~ /^(j|call)/ && REL[i]) { why = "relocated " m " at " A[i] " (its target is not in this disassembly)"; kind = "unrecognised" }
            else if (!writes_flags(m) && !no_flags(m)) { why = "instruction " m " at " A[i]; kind = "unrecognised" }
            # A plain ret only: ret $n also pops bytes of the caller stack, and the
            # 16-bit retw is refused by the mnemonic list above.
            else if (m ~ /^ret/ && OPS[i] != "") { why = m " " OPS[i] " at " A[i] " (only a plain ret returns with the stack as it was)"; kind = "unrecognised" }
            # A relocation is accepted only on a read into a register from a
            # rip-relative operand (the helpers load __tls_foreign, __hostos,
            # __tls_index this way); anything else that names another symbol
            # (lea of an address, a store) is not followed.
            else if (REL[i] && !(OPS[i] ~ /\(%rip\)/ && (read_only(m) || (m ~ /^(mov[bwlq]?|movs[bwlq][bwlq]|movz[bwlq][bwlq])$/ && (dests(OPS[i], m) || 1) && D1 !~ /\(/)))) {
                why = "relocated " m " at " A[i] " (only a rip-relative read into a register is followed)"; kind = "unrecognised" }
            else {
                # At ANY depth: no push / pop (they move the stack a ret reads
                # its address from), no write to memory or %rsp (a return
                # address or the saved flags), so every ret returns to the
                # caller with the stack as it was.
                dests(OPS[i], m)
                if (m ~ /^(push|pop)/) { why = m " at " A[i] (d ? " inside a pushf bracket" : " (moves the stack ret reads)"); kind = "unrecognised" }
                else if (!read_only(m) && m !~ /^(j|ret|nop|endbr|call)/ && (touches_frame(D1) || (D2 != "" && touches_frame(D2)))) {
                    why = m " writing " (touches_frame(D1) ? D1 : D2) " at " A[i] (d ? " inside a pushf bracket" : ""); kind = "unrecognised" }
                # A helper must not change a segment register (a %fs or
                # %gs load moves the TLS base the helpers read).
                else if (D1 ~ /^%(cs|ds|es|fs|gs|ss)$/ || D2 ~ /^%(cs|ds|es|fs|gs|ss)$/) {
                    why = m " writing a segment register at " A[i]; kind = "unrecognised" }
                # A call is never followed (what it does to EFLAGS is not in
                # this function), so it is never evidence either way.
                else if (m ~ /^call/) { why = m " at " A[i] (d ? " inside a pushf bracket" : " (not followed)"); kind = "unrecognised" }
                else if (d == 0 && writes_flags(m)) why = m " at " A[i] " with no pushf open"
            }
            if (why != "") break
            if (m ~ /^ret/) { if (d != 0) why = "ret at " A[i] " with " d " pushf open"; continue }
            if (m ~ /^j/) {
                t = T[i]
                if (!(t in IDX)) { why = "jump to " (t < 0 ? "an unparsed target" : "an address outside the function") " at " A[i]; kind = "unrecognised"; break }
                nx = IDX[t]
                if (nx in DEP) { if (DEP[nx] != d) { why = "depth conflict at " A[nx]; kind = "unrecognised" } } else { DEP[nx] = d; Q[++q] = nx }
                if (m ~ /^jmp/) continue
            }
            if (why != "") break
            if (i + 1 > n) { why = "falls off the end after " A[i]; kind = "unrecognised"; break }
            nx = i + 1
            if (nx in DEP) { if (DEP[nx] != d) { why = "depth conflict at " A[nx]; kind = "unrecognised" } } else { DEP[nx] = d; Q[++q] = nx }
        }
        print fn, (why == "" ? "preserves" : kind " " why)
        fn = ""; delete M; delete A; delete T; delete IDX; delete DEP; delete Q; delete IND; delete REL; delete OPS; n = 0
    }
    /^[0-9a-f]+ <[^>]+>:$/ {
        finish(); name = $2; gsub(/[<>:]/, "", name)
        fn = (name ~ /^__get_tls_[A-Za-z0-9_]+$/) ? name : ""
        n = 0; next }
    # A relocation line belongs to the instruction before it.
    fn != "" && /^[ \t]+[0-9a-f]+: R_/ { if (n > 0) REL[n] = 1; next }
    fn != "" && /^ *[0-9a-f]+:\t/ {
        np = split($0, p, "\t"); a = p[1]; gsub(/[ :]/, "", a)
        ins = p[np]; sub(/[ \t]*#.*$/, "", ins)
        # Drop prefixes so the mnemonic is the instruction itself.
        # data16 is not dropped: on a near jmp / call / ret AMD honours it and
        # truncates RIP to 16 bits, so the analysed path would not be the one
        # executed. Left in place it is an unrecognised mnemonic.
        while (ins ~ /^(lock|rep|repz|repnz|repe|repne|notrack|bnd|cs|ds|ss|es|fs|gs) /) sub(/^[a-z0-9]+ /, "", ins)
        nw = split(ins, w, /[ \t]+/); m = w[1]
        ops = ins; sub(/^[^ \t]+[ \t]*/, "", ops)
        n++; M[n] = m; A[n] = a; IDX[hexv(a)] = n; OPS[n] = ops; REL[n] = 0
        IND[n] = (m ~ /^(j|call)/ && w[2] ~ /^\*/) ? 1 : 0
        if (m ~ /^j/ && w[2] ~ /^[0-9a-f]+$/) T[n] = hexv(w[2]); else if (m ~ /^j/) T[n] = -1
        next }
    /^$/ { finish() }
    END { finish() }'
}

# signatures FILE: "<function>\t<normalised instruction>" for every helper
# (and Hull's slow path) in a LINKED image: addresses dropped, rip-relative
# operands and call targets named by symbol, branch targets as the index of
# the instruction they reach within the function. Functions are found by the
# ADDRESS the symbol table gives them, not by objdump's label: objdump names an
# address after one symbol only (Hull's slow path starts at the global
# __privileged_start, so it is printed under that name).
signatures() {
    # Symbol-table addresses: the functions compared, the data the helpers
    # read, and the weak callee of the slow path. Every reference below is
    # resolved to one of these EXACT addresses or rendered as unresolved with
    # its raw address, which never matches another image: objdump's own
    # "<name+off>" text names the nearest symbol, which is not evidence of
    # anything (a call to hl_cosmo_get_tls_slow+1 printed as
    # <__privileged_start+0x1>).
    "$nm" "$1" 2>/dev/null | awk 'NF >= 3 && $(NF-1) !~ /^[Uu]$/ && $NF ~ /^(__get_tls_[A-Za-z0-9_]+|hl_cosmo_get_tls_slow)$/ { print "F", $1, $NF }
        NF >= 3 && $(NF-1) !~ /^[Uu]$/ && $NF ~ /^(__tls_foreign|__hostos|__tls_index|__tls_foreign_slow)$/ { print "D", $1, $NF }' > "$tmp/map"
    "$od" -d --no-show-raw-insn "$1" | awk -v map="$tmp/map" '
    function hexv(s,   i, c, v) { v = 0; s = tolower(s)
        for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", substr(s, i, 1)); if (!c) return -1; v = v * 16 + c - 1 }
        return v }
    BEGIN {
        while ((getline line < map) > 0) { split(line, f, " ")
            if (f[1] == "F") FN[hexv(f[2])] = f[3]; else { DATA[hexv(f[2])] = f[3]; HAVE[f[3]] = 1 } } }
    function flush(   i, t) {
        if (fn == "") return
        if (n == 0) print fn "\t<empty>"
        for (i = 1; i <= n; i++) {
            t = TXT[i]
            if (TGT[i] != "") t = t " " ((hexv(TGT[i]) in IDX) ? "@" IDX[hexv(TGT[i])] : "@outside-" TGT[i])
            print fn "\t" t
        }
        fn = ""; n = 0; delete TXT; delete TGT; delete IDX
    }
    /^[0-9a-f]+ <[^>]+>:$/ {
        flush(); at = hexv($1)
        fn = (at in FN) ? FN[at] : ""
        next }
    fn != "" && /^ *[0-9a-f]+:\t/ {
        np = split($0, p, "\t"); a = p[1]; gsub(/[ :]/, "", a)
        ins = p[np]; ref = ""
        if (match(ins, /# [0-9a-f]+ </)) { ref = substr(ins, RSTART + 2, RLENGTH - 4) }
        sub(/[ \t]*#.*$/, "", ins)
        if (ins ~ /\(%rip\)/) {
            # A rip-relative operand must be exactly one of the data the helpers read.
            r = (ref != "" && (hexv(ref) in DATA) && DATA[hexv(ref)] != "__tls_foreign_slow") ? "<" DATA[hexv(ref)] ">" : "<unresolved-" ref ">"
            gsub(/-?0x[0-9a-f]+\(%rip\)/, r "(%rip)", ins)
        }
        n++; IDX[hexv(a)] = n; TGT[n] = ""
        nw = split(ins, w, /[ \t]+/)
        if (w[1] ~ /^j/ && w[2] ~ /^[0-9a-f]+$/) { TGT[n] = w[2]; ins = w[1] }
        else if (w[1] ~ /^call/ && w[2] ~ /^[0-9a-f]+$/) {
            t = hexv(w[2])
            if (t in FN) ins = w[1] " <" FN[t] ">"
            # Only the slow path calls the weak __tls_foreign_slow: at its
            # exact address, or at 0 when the image does not define it.
            else if (fn == "hl_cosmo_get_tls_slow" && ((t in DATA && DATA[t] == "__tls_foreign_slow") || (t == 0 && !("__tls_foreign_slow" in HAVE)))) ins = w[1] " <__tls_foreign_slow>"
            else ins = w[1] " <unresolved-" w[2] ">"
        }
        gsub(/[ \t]+/, " ", ins)
        TXT[n] = ins
        next }
    /^$/ { flush() }
    END { flush() }'
}

# unbracketed SIGNATURES-FILE HELPER...: one line per helper that is not
# bracketed: first instruction pushfq, exactly one pushf, and every ret directly
# after a popfq. Read from the normalised signatures of the LINKED image.
unbracketed() {
    f=$1; shift
    for h in "$@"; do
        awk -F '\t' -v h="$h" '
            $1 == h { n++; I[n] = $2 }
            END {
                if (n == 0) { print h ": not in the disassembly"; exit }
                if (I[1] !~ /^pushfq?$/) { print h ": does not begin with pushfq (" I[1] ")"; exit }
                np = 0
                for (i = 1; i <= n; i++) {
                    if (I[i] ~ /^pushf/) np++
                    if (I[i] ~ /^ret/ && (i == 1 || I[i-1] !~ /^popfq?$/)) { print h ": ret at instruction " i " not directly after popfq"; exit }
                }
                if (np != 1) print h ": " np " pushf (want 1)"
            }' "$f"
    done
}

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
    img=${2:?usage: check_cosmo_tls_flags.sh image IMAGE REFERENCE}
    ref=${3:?usage: check_cosmo_tls_flags.sh image IMAGE REFERENCE}
    need "$od"; need "$nm"
    [ -f "$img" ] || { echo "check_cosmo_tls_flags: $img: no such file" >&2; exit 2; }
    helpers=$(defined "$img")
    if [ -z "$helpers" ]; then
        echo "check_cosmo_tls_flags: $img defines no __get_tls_* helpers (pre-5.x toolchain): ok"
        exit 0
    fi
    [ -f "$ref" ] || { echo "check_cosmo_tls_flags: reference $ref: no such file" >&2; exit 2; }
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/tlsimg.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    signatures "$img" > "$tmp/img"
    signatures "$ref" > "$tmp/ref"
    bad=""
    for f in $helpers hl_cosmo_get_tls_slow; do
        grep "^$f	" "$tmp/img" > "$tmp/i" || true
        grep "^$f	" "$tmp/ref" > "$tmp/r" || true
        if [ ! -s "$tmp/r" ]; then bad="$bad
  $f: not in the reference image (is REFERENCE linked from tls_flags_reference.c?)"
        elif [ ! -s "$tmp/i" ]; then bad="$bad
  $f: defined but not found in the disassembly"
        elif ! cmp -s "$tmp/i" "$tmp/r"; then bad="$bad
  $f: differs from Hull's helper: $(diff "$tmp/r" "$tmp/i" | grep '^[<>]' | head -2 | tr '\t\n' '  ')"
        fi
    done
    # Identity shows only that the image links what cosmo_tls_flags.c
    # compiles to; this shows that code saves and restores EFLAGS.
    unb=$(unbracketed "$tmp/img" $helpers)
    [ -z "$unb" ] || bad="$bad
$(printf '%s\n' "$unb" | sed 's/^/  /') (not bracketed by pushfq / popfq)"
    if [ -n "$bad" ]; then
        echo "check_cosmo_tls_flags: FAIL: $img does not link exactly Hull's flag-preserving TLS helpers:$bad" >&2
        echo "  (jart/cosmopolitan#1558; Hull's override is src/hull/shared/cosmo_tls_flags.c -" >&2
        echo "   was it compiled with HL_COSMO_TLS_HELPERS and linked ahead of libcosmo?)" >&2
        exit 1
    fi
    echo "check_cosmo_tls_flags: $img: all $(printf '%s\n' $helpers | wc -l | tr -d ' ') __get_tls_* helpers and the slow path are exactly Hull's, every helper bracketed by pushfq / popfq: ok"
    ;;
upstream)
    lib=${2:?usage: check_cosmo_tls_flags.sh upstream LIBCOSMO_A}
    need "$od"; need "$nm"; need "$ar"
    [ -f "$lib" ] || { echo "check_cosmo_tls_flags: $lib: no such file" >&2; exit 2; }
    # The members that DEFINE the helpers, by symbol: whatever upstream names them.
    members=$("$nm" -A "$lib" 2>/dev/null | awk -v re="$HELPER_RE" '$(NF-1) ~ /^[TW]$/ && $NF ~ re { split($1, p, ":"); print p[2] }' | sort -u)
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
        # Not a "fixed": none is shown to clobber, so the shipped helpers no
        # longer have the known broken shape, but $nunk are not shown to
        # preserve EFLAGS either. A fix shaped like Hull's (a register-saving
        # slow path) lands here. Exit 3, distinct from "cannot run".
        echo "check_cosmo_tls_flags: upstream: CHANGED: none of the $total __get_tls_* helpers is shown to clobber EFLAGS any more, $nunk unrecognised:"
        echo "  the toolchain's helpers no longer have the jart/cosmopolitan#1558 shape. Review the unrecognised ones by hand;"
        echo "  the override stays until that review and the toolchain-only Windows repro both say they preserve EFLAGS."
        exit 3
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
        want=$(sed -n 's/^# EXPECT: //p' "$s")
        ok=1
        [ -n "$v" ] || ok=0
        # Every helper of the fixture must be judged as its name says.
        while IFS= read -r line; do
            [ -n "$line" ] || continue
            case "$b" in
                preserve_*) case "$line" in *" preserves") ;; *) ok=0 ;; esac ;;
                clobber_*)  case "$line" in *" clobbers "*) ;; *) ok=0 ;; esac ;;
                unknown_*)  case "$line" in *" unrecognised "*) [ -n "$want" ] && printf '%s' "$line" | grep -q -- "$want" || ok=0 ;; *) ok=0 ;; esac ;;
                *) ok=0 ;;
            esac
        done <<EOF
$v
EOF
        if [ "$ok" -eq 1 ]; then
            printf '  ok    %-26s %s\n' "$b" "$(printf '%s' "$v" | tr '\n' ';')"
        else
            printf '  FAIL  %-26s %s%s\n' "$b" "${v:-<no helper found>}" "${want:+ (expected: $want)}"; fails=$((fails + 1))
        fi
    done
    [ "$ran" -gt 0 ] || { echo "check_cosmo_tls_flags: selftest: no fixtures in $dir" >&2; exit 2; }
    [ "$fails" -eq 0 ] || { echo "check_cosmo_tls_flags: selftest: $fails of $ran fixtures misjudged" >&2; exit 1; }
    echo "check_cosmo_tls_flags: selftest: all $ran fixtures judged correctly"
    ;;
*)
    echo "usage: check_cosmo_tls_flags.sh image IMAGE REFERENCE | upstream LIBCOSMO_A | selftest FIXTURE_DIR" >&2
    exit 2
    ;;
esac
