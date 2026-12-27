# usage: baseline.sh <tag> <cosmo dir>   - same commit, own worktree per toolchain
tag=$1; cdir=$2; rev=1da5d9e41
export PATH="$PATH:/c/probe/$cdir/bin"; MK=/usr/bin/make
export TMP="${TMP:-/c/Users/$USER/AppData/Local/Temp}" TEMP="${TEMP:-$TMP}"
W=/c/probe/bl-$tag; L=/c/probe/bl-$tag-logs
cd /c/probe/hull && git worktree remove --force $W 2>/dev/null; rm -rf $W $L; git worktree prune
git worktree add -q --detach $W $rev && cd $W && git submodule update -q --init vendor/keel vendor/wamr || exit 1
mkdir -p $L; echo "[$tag] HEAD $(git log --oneline -1 | cut -c1-60) | $(cosmocc --version 2>&1 | head -1) | $(command -v cosmocc) | $($MK --version | head -1)"
ENF="test_host test_tool test_vfs test_static test_cacert test_dispatch test_csp test_parse_size test_signature test_release test_fs test_compiler test_lua test_js test_crypto test_db test_db_backend test_blob test_release_io test_cli_log test_embed test_sbom test_obj_emit test_verify_self test_hex test_arena test_seal_arena test_path_normalize test_mime test_host_match test_module_registry test_module_resolver test_manifest_seal test_time test_env test_tools_install test_tar"
t=""; for s in $ENF; do t="$t build/$s"; done
J=${J:-4}; WL=$(cygpath -w $L/hangs.log)
( while [ ! -f $L/.built ]; do powershell -NoProfile -File 'C:\probe\hangkill.ps1' "$WL" >/dev/null 2>&1; sleep 60; done ) &
$MK CC=cosmocc AR=ar HL_OPT=-O0 HL_ENABLE_WASM=1 -k -j$J $t > $L/build.log 2>&1; echo "[$tag] build pass1 -j$J rc=$?"
$MK CC=cosmocc AR=ar HL_OPT=-O0 HL_ENABLE_WASM=1 -k -j1 $t > $L/build2.log 2>&1; echo "[$tag] build pass2 -j1 rc=$?"
touch $L/.built; wait
[ -f $L/hangs.log ] && sed "s/^/[$tag] HANG /" $L/hangs.log
for s in $ENF; do
  [ -x build/$s ] || { echo "[$tag] $s NOT BUILT"; continue; }
  for r in 1 2 3; do HULL_QUIET_AOT=1 ./build/$s > $L/$s.$r.log 2>&1; done
  sum=""; for r in 1 2 3; do
    if grep -qE '^\[==========\] [0-9]+ test cases ran' $L/$s.$r.log; then n=$(sed -n 's/^\[  FAILED  \] \([0-9]*\) tests.*/\1/p' $L/$s.$r.log | head -1); sum="$sum ${n:-0}"; else sum="$sum crash"; fi
  done
  echo "[$tag] $s:$sum"
  cat $L/$s.[123].log | grep -E '^\[  FAILED  \] [a-z_0-9]+\.[a-z_0-9]+$' | sort | uniq -c | sed "s/^/[$tag]   /"
done
echo "[$tag] DONE"
