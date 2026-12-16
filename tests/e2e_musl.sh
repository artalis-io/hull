#!/bin/sh
# E2E test: Hull builds and runs on musl (Alpine).
#
# Hull is developed on glibc + macOS; musl's stricter dynamic loader exposes
# bugs those never hit (e.g. the .rodata-vs-.data.rel.ro relocation crash fixed
# in the compiler-free emitter). This test locks musl support in CI.
#
# It builds hull under musl, then builds two apps through the DEFAULT (emit)
# path and runs them:
#   1. a compute app.main   - proves emit-path binaries load on musl (the
#      relocation-in-.data.rel.ro regression: was SIGSEGV in ld-musl do_relocs).
#   2. an HTTP server app    - proves the full server runtime serves a request.
#
# Dual mode: on a musl host it builds directly; elsewhere (dev macOS/glibc, CI
# ubuntu) it re-execs itself inside an alpine:3.20 Docker container. So the CI
# job is a plain ubuntu runner (avoids actions/checkout's glibc-node breakage on
# an alpine container), and `make e2e-musl` just works on a dev box with Docker.
#
# Usage: sh tests/e2e_musl.sh   /   make e2e-musl
# See docs/musl_build.md.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

. "$(dirname "$0")/lib/hull_docker.sh"

set -u

SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"

# On a musl Linux? Definitive: macOS is Darwin and glibc Linux has no
# /lib/ld-musl-*, so both correctly resolve to 0. HULL_MUSL_INNER is a recursion
# sentinel: the Docker re-exec sets it so the inner run never loops even if this
# probe were ever wrong.
ON_MUSL=0
if [ "$(uname -s)" = "Linux" ] && ls /lib/ld-musl-* >/dev/null 2>&1; then
    ON_MUSL=1
fi

# ── Not on musl: re-exec inside Alpine via Docker ──────────────────────────
if [ "${HULL_MUSL_INNER:-0}" != "1" ] && [ "$ON_MUSL" != "1" ]; then
    if ! hull_docker_runs_linux; then
        echo "SKIP: host is not musl, and no docker able to run a linux container"
        exit 0
    fi
    echo "== e2e_musl: host is not musl - re-exec inside alpine:3.20 =="
    exec docker run --rm -e HULL_MUSL_INNER=1 -v "$SRCDIR":/src:ro alpine:3.20 sh -c '
        set -u
        apk add --no-cache build-base clang lld make xxd bash git perl linux-headers \
            >/dev/null 2>&1 || { echo "SKIP: apk add failed (network?)"; exit 0; }
        # Copy the read-only mount to a writable layer and strip any host-built
        # (macOS/glibc) objects so everything recompiles native under musl.
        cp -a /src/. /work/ 2>/dev/null || true
        cd /work
        find . -name "*.o" -delete 2>/dev/null || true
        find . -name "*.a" -delete 2>/dev/null || true
        rm -rf build
        exec sh tests/e2e_musl.sh
    '
fi

# ── On musl from here ──────────────────────────────────────────────────────
PASS=0; FAIL=0; WORKDIR=""; SRV=""
cleanup() {
    [ -n "$SRV" ] && { kill "$SRV" 2>/dev/null || true; wait "$SRV" 2>/dev/null || true; }
    [ -n "$WORKDIR" ] && [ -d "$WORKDIR" ] && rm -rf "$WORKDIR"
}
trap cleanup EXIT INT TERM
ok()  { PASS=$((PASS + 1)); echo "  ok   $1"; }
bad() { FAIL=$((FAIL + 1)); echo "  FAIL $1"; }

JOBS="$(nproc 2>/dev/null || echo 2)"
echo "== building hull on musl ($(cc -dumpmachine 2>/dev/null)) =="
if ! make -j"$JOBS" >/tmp/musl_mk.log 2>&1; then
    echo "FAIL: make (musl build)"; tail -25 /tmp/musl_mk.log; exit 1
fi
if ! make platform -j"$JOBS" >/tmp/musl_mp.log 2>&1; then
    echo "FAIL: make platform (musl)"; tail -25 /tmp/musl_mp.log; exit 1
fi
HULL="$SRCDIR/build/hull"
"$HULL" version || { echo "FAIL: hull does not run on musl"; exit 1; }
echo

WORKDIR="$(mktemp -d)"

# [1] compute app.main via the emit path - the #192 regression lock.
mkdir -p "$WORKDIR/compute"
printf 'app.manifest({ modules = {} })\napp.main(function(ctx) ctx.stdout:write("musl compute ok\\n"); return 0 end)\n' \
    > "$WORKDIR/compute/app.lua"
if "$HULL" build "$WORKDIR/compute" --no-verify-platform -o "$WORKDIR/compute/bin" \
        >/tmp/musl_c.log 2>&1; then
    out="$("$WORKDIR/compute/bin" --hull-no-sandbox 2>/dev/null || true)"
    if [ "$out" = "musl compute ok" ]; then
        ok "compute emit-path app builds + runs on musl (no ld-musl reloc crash)"
    else
        bad "compute emit-path app ran but output was '$out'"
    fi
else
    bad "compute emit-path app build"; tail -10 /tmp/musl_c.log
fi

# [2] HTTP server via the emit path - full server runtime on musl.
mkdir -p "$WORKDIR/http"
printf 'app.manifest({ modules = { "hull/http-server@1" } })\napp.get("/", function(req, res) res:text("hi from musl") end)\n' \
    > "$WORKDIR/http/app.lua"
if "$HULL" build "$WORKDIR/http" --no-verify-platform -o "$WORKDIR/http/srv" \
        >/tmp/musl_h.log 2>&1; then
    "$WORKDIR/http/srv" -p 8137 --hull-no-sandbox >/tmp/musl_srv.log 2>&1 &
    SRV=$!
    sleep 1
    body="$(wget -qO- http://127.0.0.1:8137/ 2>/dev/null || true)"
    kill "$SRV" 2>/dev/null || true; wait "$SRV" 2>/dev/null || true; SRV=""
    if [ "$body" = "hi from musl" ]; then
        ok "HTTP server emit-path app serves a request on musl"
    else
        bad "HTTP server responded '$body' (expected 'hi from musl')"; tail -6 /tmp/musl_srv.log
    fi
else
    bad "HTTP server app build"; tail -10 /tmp/musl_h.log
fi

# [3] Tier B: a FULLY STATIC musl binary via --linker=lld-static (ld.lld invoked
# directly - no cc driving the link). Needs lld + the musl floor (crt1.o/libc.a
# in /usr/lib, from musl-dev) + libgcc (found via `cc -print-libgcc-file-name`).
if command -v ld.lld >/dev/null 2>&1 && [ -r /usr/lib/crt1.o ]; then
    mkdir -p "$WORKDIR/static"
    printf 'app.manifest({ modules = {} })\napp.main(function() return 0 end)\n' \
        > "$WORKDIR/static/app.lua"
    if HULL_LIBC_DIR=/usr/lib "$HULL" build "$WORKDIR/static" --no-verify-platform \
            --linker=lld-static -o "$WORKDIR/static/bin" >/tmp/musl_t.log 2>&1; then
        # static iff no PT_INTERP program header; plus it must run.
        if readelf -l "$WORKDIR/static/bin" 2>/dev/null | grep -q INTERP; then
            bad "Tier B binary is not static (has a PT_INTERP)"
        elif "$WORKDIR/static/bin" --hull-no-sandbox >/dev/null 2>&1; then
            ok "Tier B (--linker=lld-static) builds a fully static musl binary that runs"
        else
            bad "Tier B static binary did not run cleanly"
        fi
        # A static PIE (ELF type DYN, from rcrt1.o), with the app-link
        # hardening every hull build app has (H5): the same checks the
        # release gate makes.
        if readelf -h "$WORKDIR/static/bin" 2>/dev/null | grep -qE 'Type:[[:space:]]+DYN'; then
            ok "Tier B binary is a static PIE (ELF type DYN, no interpreter)"
        else
            bad "Tier B binary is not a PIE: $(readelf -h "$WORKDIR/static/bin" 2>/dev/null | grep 'Type:')"
        fi
        sh scripts/check_hardening.sh "$WORKDIR/static/bin" > /tmp/musl_hard.log 2>&1 || true
        for p in "PIE / ASLR" "RELRO " "BIND_NOW" "NX stack"; do
            if grep -F "[PASS] $p" /tmp/musl_hard.log >/dev/null; then
                ok "Tier B hardening: $p"
            else
                bad "Tier B hardening: $p ($(grep -F "$p" /tmp/musl_hard.log | head -1))"
            fi
        done
    else
        bad "Tier B (--linker=lld-static) build"; tail -12 /tmp/musl_t.log
    fi

    # A floor without rcrt1.o (assembled before the floor shipped it) cannot
    # make a static PIE: the build is refused, naming the fix.
    oldfloor="$WORKDIR/floor-no-rcrt1"; mkdir -p "$oldfloor"
    for f in crt1.o crti.o crtn.o libc.a; do cp "/usr/lib/$f" "$oldfloor/$f"; done
    if HULL_LIBC_DIR="$oldfloor" "$HULL" build "$WORKDIR/static" --no-verify-platform \
            --linker=lld-static -o "$WORKDIR/static/old" >/tmp/musl_old.log 2>&1; then
        bad "Tier B with a floor lacking rcrt1.o built (expected a refusal)"
    elif grep -q 'no rcrt1.o' /tmp/musl_old.log; then
        ok "Tier B refuses a floor without rcrt1.o, naming the fix"
    else
        bad "Tier B floor without rcrt1.o: unexpected failure"; tail -6 /tmp/musl_old.log
    fi

    # A PATH with ONLY ld.lld/lld (no cc/gcc), to prove the link needs no cc.
    ccfree="$(mktemp -d)"
    ln -sf "$(command -v ld.lld)" "$ccfree/ld.lld"
    [ -n "$(command -v lld || true)" ] && ln -sf "$(command -v lld)" "$ccfree/lld"

    # [4] cc-free: with no cc on PATH, libgcc is found by glob (not `cc -print-...`).
    if PATH="$ccfree" HULL_LIBC_DIR=/usr/lib "$HULL" build "$WORKDIR/static" \
            --no-verify-platform --linker=lld-static -o "$WORKDIR/ccfree" \
            >/tmp/musl_cf.log 2>&1 \
       && "$WORKDIR/ccfree" --hull-no-sandbox >/dev/null 2>&1; then
        ok "Tier B links with NO cc on PATH (libgcc found by glob, not cc)"
    else
        bad "Tier B cc-free build"; tail -10 /tmp/musl_cf.log
    fi

    # [5] self-contained via an installed bundle: assemble
    # ~/.hull/tools/libc-musl-<arch> (crt*.o + libc.a + libgcc.a), then build with
    # NO cc AND no HULL_LIBC_DIR/HULL_LIBGCC - the bundle supplies everything.
    arch="$(uname -m)"; [ "$arch" = arm64 ] && arch=aarch64
    floor="${HOME:-/root}/.hull/tools/libc-musl-$arch"
    if sh scripts/build_musl_floor.sh "$floor" >/tmp/musl_floor.log 2>&1; then
        if PATH="$ccfree" "$HULL" build "$WORKDIR/static" --no-verify-platform \
                --linker=lld-static -o "$WORKDIR/bundle" >/tmp/musl_bn.log 2>&1 \
           && "$WORKDIR/bundle" --hull-no-sandbox >/dev/null 2>&1; then
            ok "Tier B self-contained via installed libc-musl-$arch bundle (no cc, no HULL_LIBC_DIR)"
        else
            bad "Tier B bundle build"; tail -10 /tmp/musl_bn.log
        fi
        rm -rf "$floor"
    else
        bad "assemble libc-musl bundle"; tail -6 /tmp/musl_floor.log
    fi
    rm -rf "$ccfree"
else
    echo "  skip Tier B (no ld.lld or no musl floor at /usr/lib)"
fi

echo
echo "== e2e_musl: $PASS passed, $FAIL failed =="
[ "$FAIL" -eq 0 ]
