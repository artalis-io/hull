# usage: probe.sh <tag> <cosmodir>  - apply the #1375 probes to the baseline worktree and run them
tag=$1; cdir=$2; export PATH="$PATH:/c/probe/$cdir/bin"; MK=/usr/bin/make
cd /c/probe/bl-$tag || exit 1
git checkout -q -- tests/hull/cap/test_fs.c tests/hull/cap/test_tool.c; git apply /c/probe/probe1375.patch || exit 1
$MK CC=cosmocc AR=ar HL_OPT=-O0 HL_ENABLE_WASM=1 -j1 build/test_fs build/test_tool > /c/probe/probe-$tag.build.log 2>&1; echo "[$tag] build rc=$? $(cosmocc --version | head -1)"
for t in test_fs test_tool; do ./build/$t --filter='probe1375.*' 2>&1 | grep -E 'PROBE|OK \]|FAILED' | sed "s/^/[$tag] /"; done
