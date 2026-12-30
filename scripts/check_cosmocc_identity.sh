#!/bin/sh
# check_cosmocc_identity.sh - which cosmocc is CC? (mk/toolchain.mk policy)
#
#   check_cosmocc_identity.sh CC GCC_VER X86_SHA AARCH64_SHA REF_X86 REF_AARCH64 [CACHE]
#
# Prints ONE line and exits 0 (the Makefile reads the line at parse time):
#   qualified <text>     the libcosmo.a pair and the GCC version are the qualified ones
#   reference <text>     the historical reference toolchain (not qualified)
#   unqualified <text>   any other toolchain, or one that cannot be identified
#
# The driver is resolved through PATH and symbolic links to its tree root
# (<root>/bin/<driver>), and the tree's <root>/{x86_64,aarch64}-linux-cosmo/
# lib/libcosmo.a are hashed. CACHE, when given, keeps the verdict keyed by the
# driver's and both archives' path, inode, size and mtime, so a repeated make
# does not rehash ~120 MB. Anything that cannot be read is unqualified (fail closed).
#
# SPDX-License-Identifier: AGPL-3.0-or-later

cc=$1 want_gcc=$2 want_x86=$3 want_arm=$4 ref_x86=$5 ref_arm=$6 cache=${7:-}

say() { printf '%s\n' "$*"; exit 0; }

# The driver word (CC may carry flags: "cosmocc -O2").
set -- $cc
drv=$1
[ -n "$drv" ] || say "unqualified empty CC"
p=$(command -v "$drv" 2>/dev/null) || p=
[ -n "$p" ] && [ -f "$p" ] || say "unqualified driver '$drv' not found"

# Follow symbolic links to the real driver, so /usr/local/bin/cosmocc -> the tree.
n=0
while [ -h "$p" ] && [ "$n" -lt 32 ]; do
    l=$(readlink "$p") || break
    case $l in
        /*) p=$l ;;
        *)  p=$(dirname "$p")/$l ;;
    esac
    n=$((n + 1))
done
root=$(cd "$(dirname "$p")/.." 2>/dev/null && pwd -P) || root=
[ -n "$root" ] || say "unqualified cannot resolve the tree of '$p'"
lx="$root/x86_64-linux-cosmo/lib/libcosmo.a"
la="$root/aarch64-linux-cosmo/lib/libcosmo.a"
[ -f "$lx" ] && [ -f "$la" ] || say "unqualified no libcosmo.a pair under $root"

# The cache key: path, inode, size and sub-second mtime of the driver and both
# archives (GNU stat, else BSD stat; with neither, no cache).
key=
if [ -n "$cache" ]; then
    st=$(stat -L -c '%n %i %s %.9Y' "$p" "$lx" "$la" 2>/dev/null) ||
        st=$(stat -L -f '%N %i %z %Fm' "$p" "$lx" "$la" 2>/dev/null) || st=
    [ -n "$st" ] || cache=
    key="v2|$(printf '%s' "$st" | tr '\n' '|')"
fi
if [ -n "$cache" ]; then
    if [ -f "$cache" ] && [ "$(sed -n 1p "$cache")" = "$key" ]; then
        line=$(sed -n 2p "$cache")
        [ -n "$line" ] && say "$line"
    fi
fi

if command -v sha256sum >/dev/null 2>&1; then
    sha() { sha256sum "$1" | cut -d' ' -f1; }
else
    sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi
hx=$(sha "$lx") ha=$(sha "$la")
ver=$("$p" --version 2>/dev/null | sed -n 1p)
gcc=$(printf '%s\n' "$ver" | sed -n 's/.*(GCC) \([0-9][0-9.]*\).*/\1/p')

if [ "$hx" = "$want_x86" ] && [ "$ha" = "$want_arm" ] && [ "$gcc" = "$want_gcc" ]; then
    line="qualified $root (GCC $gcc)"
elif [ "$hx" = "$ref_x86" ] && [ "$ha" = "$ref_arm" ]; then
    line="reference $root (GCC ${gcc:-unknown})"
else
    line="unqualified $root (GCC ${gcc:-unknown}, libcosmo.a x86_64 $(printf %.12s "$hx") aarch64 $(printf %.12s "$ha"))"
fi

if [ -n "$cache" ] && mkdir -p "$(dirname "$cache")" 2>/dev/null; then
    printf '%s\n%s\n' "$key" "$line" > "$cache.tmp.$$" && mv -f "$cache.tmp.$$" "$cache"
fi
say "$line"
