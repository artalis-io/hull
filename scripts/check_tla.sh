#!/bin/sh
# Model-check docs/design/tla: every model clean, every fault variant caught.
#
#   sh scripts/check_tla.sh            (make check-tla)
#
# Needs Java 11+ (java on PATH, or JAVA=/path/to/java). TLC is the pinned
# tla2tools.jar below, fetched once into build/tla/ and checked by SHA-256;
# TLA_JAR=/path/to/tla2tools.jar uses a local copy (still checked).
# SPDX-License-Identifier: AGPL-3.0-or-later
set -eu

TLA_VERSION=v1.7.4                     # TLC 2.19, 08 August 2024 (a fixed release)
TLA_SHA256=936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88
TLA_URL=https://github.com/tlaplus/tlaplus/releases/download/$TLA_VERSION/tla2tools.jar

ROOT=$(cd "$(dirname "$0")/.." && pwd)
DIR="$ROOT/docs/design/tla"
JAVA=${JAVA:-java}
JAR=${TLA_JAR:-$ROOT/build/tla/tla2tools-$TLA_VERSION.jar}

"$JAVA" -version >/dev/null 2>&1 || { echo "check-tla: needs Java 11+ (set JAVA=...)"; exit 1; }
if [ ! -f "$JAR" ]; then
    mkdir -p "$(dirname "$JAR")"
    curl -fsSL --retry 3 -o "$JAR.tmp" "$TLA_URL"
    mv "$JAR.tmp" "$JAR"
fi
sum=$( (sha256sum "$JAR" 2>/dev/null || shasum -a 256 "$JAR") | awk '{print $1}')
[ "$sum" = "$TLA_SHA256" ] || { echo "check-tla: $JAR has SHA-256 $sum, expected $TLA_SHA256"; exit 1; }

work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
fail=0
tlc() {   # tlc DIR MODULE -> TLC's output on stdout
    (cd "$1" && "$JAVA" -XX:+UseParallelGC -cp "$JAR" tlc2.TLC -workers auto \
        -metadir "$work/states-$$-$(date +%s%N 2>/dev/null || date +%s)" -cleanup "$2.tla" 2>&1) || true
}

for m in HullWaiter GatewayQueue ResponseOwner EntryExit; do
    out=$(tlc "$DIR" "$m")
    if printf '%s\n' "$out" | grep -q 'Model checking completed. No error has been found.'; then
        echo "PASS: $m: $(printf '%s\n' "$out" | grep -o '[0-9,]* distinct states found' | tail -1)"
    else
        echo "FAIL: $m"; printf '%s\n' "$out" | tail -30; fail=1
    fi
done

# Reachability: each predicate of <module>.reach, negated as the only
# invariant, must be violated. A model that never reaches the states it is
# about passes for nothing.
for f in "$DIR"/*.reach; do
    m=$(basename "$f" .reach)
    grep -v '^#' "$f" > "$work/reach.list"
    while IFS='|' read -r name pred; do
        [ -n "$name" ] || continue
        mkdir -p "$work/reach"
        sed '/^====/d' "$DIR/$m.tla" > "$work/reach/$m.tla"
        printf 'Reach == ~(%s)\n====\n' "$pred" >> "$work/reach/$m.tla"
        sed -e 's/^INVARIANTS.*/INVARIANTS Reach/' -e '/^PROPERTIES/d' "$DIR/$m.cfg" > "$work/reach/$m.cfg"
        out=$(tlc "$work/reach" "$m" < /dev/null)
        if printf '%s\n' "$out" | grep -qF 'Invariant Reach is violated'; then
            echo "PASS: $m reaches: $name"
        elif ! printf '%s\n' "$out" | grep -qF 'No error has been found'; then
            echo "FAIL: $m: \"$name\" could not be checked"; printf '%s\n' "$out" | grep -E 'rror' | head -3; fail=1
        else
            echo "FAIL: $m never reaches: $name"; fail=1
        fi
    done < "$work/reach.list"
done

for d in "$DIR"/mutants/*/; do
    name=$(basename "$d"); expect=$(cat "$d/EXPECT")
    mod=$(basename "$(ls "$d"/*.tla)" .tla)
    out=$(tlc "$d" "$mod")
    if printf '%s\n' "$out" | grep -qF "$expect"; then
        echo "PASS: $name caught ($expect)"
    else
        echo "FAIL: $name not caught as \"$expect\""; printf '%s\n' "$out" | grep -E 'Error|violated|No error' | head -5; fail=1
    fi
done
rm -f "$DIR"/*_TTrace_* "$DIR"/mutants/*/*_TTrace_* 2>/dev/null || true
[ "$fail" -eq 0 ] && echo "check-tla: all models clean, all faults caught"
exit "$fail"
