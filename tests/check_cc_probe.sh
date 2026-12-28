#!/bin/sh
# Compiler-flag probe gate: Hull's parse-time flag probes (hl_cc_accepts in
# the Makefile: HL_ENABLE_LTO's -flto=thin / -flto, HL_ENABLE_CFI's
# -fsanitize=cfi-icall) must judge a flag by the object the compiler writes,
# not by its exit status alone.
#
# WHY. cosmocc's fat driver under MSYS2 on Windows exits 0 whatever happens,
# and compiles nothing from stdin. The probes used to pipe a test program into
# `$(CC) -x c -` and trust the status, so on Windows only they found -flto=thin
# "supported" by cosmocc (it is not: "LTO support has not been enabled in this
# configuration"). HL_ENABLE_LTO=1 and HL_ENABLE_CFI=1 then handed Keel -flto,
# Keel's allocator classification failed on it, and the build stopped at parse
# time, where every other host degrades to no LTO with a warning, as the
# Makefile documents.
#
# HOW. Two fake compilers stand in for $(CC):
#   liar    exits 0 and writes nothing - cosmocc under MSYS2. Every probe must
#           say no.
#   honest  writes the object it was asked for, exits 0. Every probe must say
#           yes, so the gate is not vacuous (a probe that always says no would
#           pass the liar case).
# Hull's own variables are read through a -f makefile, which is not passed to
# sub-makes. No real compiler is run, so this is the same on every host.
#
# SPDX-License-Identifier: AGPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."

MAKE="${MAKE:-make}"
# Hermetic, as check_keel_flag_propagation.sh: no outer make's flags.
unset MAKEFLAGS MFLAGS GNUMAKEFLAGS MAKELEVEL
FAILED=0
TMP=$(mktemp -d "${TMPDIR:-/tmp}/ccprobe.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

pass() { printf '  ok    %s\n' "$1"; }
bad()  { printf '  FAIL  %s\n' "$1"; FAILED=$((FAILED + 1)); }

# liar: exit 0, write nothing, read nothing.
cat > "$TMP/liar-cc" <<'EOF'
#!/bin/sh
exit 0
EOF
# honest: write the -o target (non-empty), exit 0.
cat > "$TMP/honest-cc" <<'EOF'
#!/bin/sh
out=
while [ $# -gt 0 ]; do
    case $1 in -o) out=$2; shift ;; -o*) out=${1#-o} ;; esac
    shift
done
[ -n "$out" ] && printf 'object\n' > "$out"
exit 0
EOF
# empty: create the -o target with no bytes, exit 0.
cat > "$TMP/empty-cc" <<'EOF'
#!/bin/sh
out=
while [ $# -gt 0 ]; do
    case $1 in -o) out=$2; shift ;; -o*) out=${1#-o} ;; esac
    shift
done
[ -n "$out" ] && : > "$out"
exit 0
EOF
chmod +x "$TMP/liar-cc" "$TMP/honest-cc" "$TMP/empty-cc"

cat > "$TMP/show.mk" <<'EOF'
$(info PROBE LTO=[$(HL_LTO_CFLAG)] CFI=[$(HL_CFI_CFLAG)] ANY=[$(call hl_cc_accepts,-fanything)])
EOF

# $1 = compiler, prints the PROBE line. HL_ENABLE_CFI=1 runs both probes (it
# implies LTO). The build itself is never reached: a dry run (-n) of a check-*
# goal nothing names, so the Makefile's tree guard holds on both counts (an
# earlier -q run did not count as dry and its purge deleted a build).
probe() {
    ${PROBE_ENV:-} $MAKE -s -n -f "${CC_PROBE_MAKEFILE:-Makefile}" -f "$TMP/show.mk" CC="$1" HL_ENABLE_CFI=1 check-cc-probe-nothing \
        2> "$TMP/err" | grep '^PROBE ' || true
}

echo "check-cc-probe: Hull's compiler-flag probes judge the object, not the status"

out=$(probe "$TMP/liar-cc")
case $out in
    'PROBE LTO=[] CFI=[] ANY=[]') pass "a compiler that exits 0 and writes nothing: no flag accepted" ;;
    '') bad "liar: Hull's probe variables could not be read (Makefile changed?)" ;;
    *) bad "a compiler that exits 0 and writes nothing was believed: $out" ;;
esac

# CFI also needs ld.lld, which Hull checks before its CFI probe and, when it is
# missing, drops CFI on purpose ("ld.lld was not found ... building without
# CFI"). Expect what that rule decides on this host.
out=$(probe "$TMP/honest-cc")
want_cfi='-fsanitize=cfi-icall'
if grep -q 'ld.lld was not found' "$TMP/err"; then
    want_cfi=''
    printf '  skip  honest CFI: no ld.lld on this host, so Hull drops CFI before probing\n'
fi
case $out in
    "PROBE LTO=[-flto=thin] CFI=[$want_cfi] ANY=[-fanything]")
        pass "a compiler that writes the object: its flags are accepted" ;;
    '') bad "honest: Hull's probe variables could not be read (Makefile changed?)" ;;
    *) bad "a compiler that writes the object was refused: $out" ;;
esac

out=$(probe "$TMP/empty-cc")
case $out in
    'PROBE LTO=[] CFI=[] ANY=[]') pass "a compiler that writes an empty object: no flag accepted" ;;
    '') bad "empty: Hull's probe variables could not be read (Makefile changed?)" ;;
    *) bad "a compiler that writes an empty object was believed: $out" ;;
esac

# No fresh directory to compile in: the probe must accept nothing rather than
# fall back to a fixed path an earlier run (or another user) could have
# prepared. A mktemp that always fails comes first on PATH (a nonexistent
# TMPDIR is not enough: macOS's mktemp then falls back to /tmp).
mkdir -p "$TMP/nomktemp"
printf '#!/bin/sh\nexit 1\n' > "$TMP/nomktemp/mktemp"
chmod +x "$TMP/nomktemp/mktemp"
out=$(PROBE_ENV="env PATH=$TMP/nomktemp:$PATH" probe "$TMP/honest-cc")
case $out in
    'PROBE LTO=[] CFI=[] ANY=[]') pass "no fresh temp directory: no flag accepted, even from an honest compiler" ;;
    '') bad "no-tmpdir: Hull's probe variables could not be read (Makefile changed?)" ;;
    *) bad "with no fresh temp directory a flag was still accepted: $out" ;;
esac

# A compiler named by a RELATIVE path (resolved against the source directory,
# where make runs) and one named by several words must still be probed: the
# probe compiles inside its own temp directory, which once made a relative CC
# unreachable and silently dropped LTO / CFI.
up=""; d=$(pwd)
while [ "$d" != "/" ] && [ -n "$d" ]; do up="../$up"; d=$(dirname "$d"); done
rel="${up}${TMP#/}/honest-cc"
for cc in "$rel" "sh $TMP/honest-cc"; do
    out=$(probe "$cc")
    case $out in
        *"LTO=[-flto=thin]"*"ANY=[-fanything]") pass "CC=\"$cc\" (relative or multi-word): flags accepted" ;;
        '') bad "CC=\"$cc\": Hull's probe variables could not be read" ;;
        *) bad "CC=\"$cc\" (relative or multi-word) was not probed: $out" ;;
    esac
done

if [ "$FAILED" -eq 0 ]; then
    echo "check-cc-probe: OK"
    exit 0
fi
echo "check-cc-probe: $FAILED failure(s)" >&2
exit 1
