#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
set -eu
test_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root_dir=$(CDPATH= cd -- "$test_dir/../.." && pwd)
test_bin=$(mktemp "${TMPDIR:-/tmp}/hull-lua-abort.XXXXXXXX")
trap 'rm -f "$test_bin"' EXIT HUP INT TERM
cd "$root_dir"
"${CC:-cc}" -O2 -Ivendor/lua "$test_dir/lua_abort_ownership.c" vendor/lua/*.c -lm -o "$test_bin"
chmod +x "$test_bin"
"$test_bin" "$test_dir/lua_abort_ownership.lua" rooted
"$test_bin" "$test_dir/lua_abort_ownership.lua" control
