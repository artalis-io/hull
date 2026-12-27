# one.sh <tag> <cosmodir> <target>: time a single make target in /c/probe/bl-<tag>
cd /c/probe/bl-$1 || exit 1
export PATH=$PATH:/c/probe/$2/bin
rm -f "$3" "$(dirname $3)/.aarch64/$(basename $3)"
s=$(date +%s)
timeout 900 /usr/bin/make CC=cosmocc AR=ar HL_OPT=-O0 HL_ENABLE_WASM=1 "$3" >/tmp/one-$1.log 2>&1
echo "[$1] $3 rc=$? secs=$(( $(date +%s) - s ))"
ls -la "$3" "$(dirname $3)/.aarch64/$(basename $3)" 2>&1
tail -3 /tmp/one-$1.log
