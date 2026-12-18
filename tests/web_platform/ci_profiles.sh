#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Extend the existing sanitizer job. No release keys or distribution outputs.
set -euo pipefail
driver=$PWD
out="$driver/build/encoder-profiles"
mkdir -p "$out"
rev=$(git rev-parse HEAD)
# A manual qualification can test the actual signed parent of a CI-only change.
# Never step over a production, dependency, assertion or build-system change.
if [[ ${GITHUB_EVENT_NAME:-} == workflow_dispatch &&
      $(git rev-parse HEAD^) == 1b522d25f659c84fe155a4b0857cbf51fd813374 ]] &&
   git diff --quiet HEAD^ HEAD -- . ':(exclude).github/workflows/ci.yml' \
      ':(exclude)tests/web_platform/run.py' ':(exclude)tests/web_platform/ci_profiles.sh' ':(exclude)tests/e2e_composed_sig.sh'; then
    rev=$(git rev-parse HEAD^)
fi
git log -1 --format='driver %H %T' > "$out/source.txt"
git log -1 --format='subject %H %T' "$rev" | tee -a "$out/source.txt"
parent="$HOME/artalis.io/worktrees/hull"
mkdir -p "$parent"
root=$(mktemp -d "$parent/encoder-ci.XXXXXXXX")
export WPT_ROOT="$RUNNER_TEMP/hull-wpt" WPT_FETCH=1
jobs=$(nproc)
web=(make -j"$jobs" -f Makefile -f tests/web_platform/tests.mk)
for profile in 0 1 2 3; do
    export HL_ENABLE_TEXT_ENCODER=$((profile % 2))
    export HL_ENABLE_TEXT_DECODER=$((profile / 2))
    git worktree add --detach "$root/$profile" "$rev"
    (
        cd "$root/$profile"
        git submodule update --init --recursive --depth 1
        git submodule status > "$out/dependencies-$profile.txt"
        make -j"$jobs"
        make -j"$jobs" test > "$out/native-$profile.log" 2>&1 || {
            tail -100 "$out/native-$profile.log"
            exit 1
        }
        make check-types
        HULL_E2E_EXPECT_JS=1 sh tests/e2e_project_discovery.sh
        rc=0
        "${web[@]}" web-qualification || rc=$?
        cp build/web-results.json "$out/native-$profile.json"
        test "$rc" = 0
        cp build/.build-config "$out/config-$profile.txt"
        grep -F "TEXT_ENCODER=$HL_ENABLE_TEXT_ENCODER|" build/.build-config
        nm -g --defined-only build/libhull_feature-js.a > build/js-symbols
        count=$(awk '$NF=="hl_js_install_text_encoder" {n++} END {print n+0}' build/js-symbols)
        test "$count" = "$HL_ENABLE_TEXT_ENCODER"
        grep -F "TEXT_DECODER=$HL_ENABLE_TEXT_DECODER|" build/.build-config
        count=$(awk '$NF=="hl_js_install_text_decoder" {n++} END {print n+0}' build/js-symbols)
        test "$count" = "$HL_ENABLE_TEXT_DECODER"
        make check-hardening
        build/hull sbom --format=json > "$out/sbom-$profile.json"
        sha256sum build/{hull,libhull_feature-js.a,web_host,web_scope} \
            src/hull/runtime/js/text_encoder.c vendor/quickjs/quickjs.c > "$out/hashes-$profile.txt"
    )
done

cd "$root/1"
webdir=tests/web_platform
off="$root/0/build"
python3 "$webdir/decoder_apps.py" "$off/hull" "$root/3/build/hull" tests/types/node_modules/.bin/tsc
python3 "$webdir/codec_cost.py" --decoder > "$out/decoder-cost.csv"
if python3 "$webdir/run.py" --text-decoder --root "$WPT_ROOT" --build "$off" \
    --output "$out/decoder-negative.json"; then
    echo 'Disabled decoder incorrectly credited' >&2
    exit 1
fi
python3 "$webdir/encoder_apps.py" "$off/hull" build/hull --tsc tests/types/node_modules/.bin/tsc
# Exercise the real enabled adjudicator against an independently built disabled host.
if python3 "$webdir/run.py" --text-encoder --root "$WPT_ROOT" --build "$off" \
    --output "$out/negative.json"; then
    echo 'Disabled host incorrectly accepted as enabled' >&2
    exit 1
fi
python3 "$webdir/codec_cost.py" --encoder > "$out/cost.csv"
python3 "$webdir/encoder_perf.py" "$off/hull" build/hull > "$out/perf.json"

for profile in 0 1 2 3; do
    export HL_ENABLE_TEXT_ENCODER=$((profile % 2))
    export HL_ENABLE_TEXT_DECODER=$((profile / 2))
    cd "$root/$profile"
    MAKEFLAGS="-j$jobs" sh "$driver/tests/e2e_composed_sig.sh" --encoder-profile \
        | tee "$out/composed-$profile.log"
    grep -F 'PASS: composed-sig' "$out/composed-$profile.log"
    grep -F "verified JS profile $HL_ENABLE_TEXT_ENCODER" "$out/composed-$profile.log"
    make clean
    # Append to the repository's QuickJS flags, retaining its version and -fwrapv.
    export UBSAN_OPTIONS=halt_on_error=1
    rc=0
    "${web[@]}" -f - CC=clang DEBUG=1 web-qualification <<'MK' || rc=$?
QJS_CFLAGS += -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
MK
    nm build/qjs_quickjs.o > build/qjs-symbols
    grep __asan_init build/qjs-symbols
    grep -m1 __ubsan_handle build/qjs-symbols
    cp build/web-results.json "$out/sanitized-$profile.json"
    test "$rc" = 0
done

python3 -I - "$out" "$rev" <<'PY'
import csv, json, pathlib, platform, sys
out = pathlib.Path(sys.argv[1])
def read(name):
    return json.loads((out / name).read_text())

for mode in ('native', 'sanitized'):
    for profile in (2, 3):
        decoded = read(f'{mode}-{profile}.json')
        assert decoded['hull'] == sys.argv[2] and decoded['profile_accounted']
        assert decoded['planned'] == 198 and decoded['decoder_planned'] == 421
        assert decoded['decoder_controls']['outcome'] == 'passed'
        assert decoded['decoder_counts'] == {'pass':64,'unsupported':350,'infrastructure':7}
    off, on = [read(f'{mode}-{p}.json') for p in (0, 1)]
    assert off['hull'] == on['hull'] == sys.argv[2]
    assert off['planned'] == on['planned'] == 198
    assert off['counts'] == {'unsupported': 186, 'infrastructure': 12}
    assert off['baseline_reproduced'] and off['profile'] == 'W0'
    assert on['profile_accounted'] and on['supplement']['outcome'] == 'passed'
    assert on['counts'] == {'pass': 96, 'infrastructure': 63, 'unsupported': 39}
    assert off['host_sha256'] != on['host_sha256']
    for profile, report in enumerate((off, on)):
        assert len(report['controls']) == 29
        if mode == 'native':
            hashes = (out / f'hashes-{profile}.txt').read_text().splitlines()
            assert read(f'sbom-{profile}.json')['binary_sha256'] == hashes[0].split()[0]
            assert report['host_sha256'] == hashes[2].split()[0]
        else:
            native = read(f'native-{profile}.json')
            assert report['host_sha256'] != native['host_sha256']
            for file, entry in report['files'].items():
                assert entry['raw']['results'] == native['files'][file]['raw']['results']

negative = read('negative.json')
assert negative['host_sha256'] == read('native-0.json')['host_sha256']
assert not negative['profile_accounted'] and negative['planned'] == 198
assert negative['supplement']['outcome'] == 'failed'
assert any('unexpected' in f['classification'] for f in negative['files'].values())
# Compare deterministic costs. Report noisy wall, CPU and peak RSS separately.
system = 'linux-' + {'aarch64':'arm64', 'x86_64':'x86_64'}[platform.machine()]
with open('docs/web_platform/text-encoder-cost.csv') as f:
    reference = [r[1:-2] for r in csv.reader(f) if r[0] == system]
with (out / 'cost.csv').open() as f:
    actual = [r[:-2] for r in list(csv.reader(f))[1:]]
assert len(actual) == 24 and reference == actual
perf = read('perf.json')
assert perf['bytes_per_workload'] == 120000
for name in ('off','on','strict','encode','into'):
    assert len(perf['samples'][name]) == 21
# The existing baseline specifies no pass/fail timing threshold across hosts.
metric = 'median_wall_ms_peak_KiB_cpu_ms'
baseline = json.loads(pathlib.Path('docs/web_platform/text-encoder-results.json').read_text())
reference = baseline['platforms'][system]['cli'][metric]
delta = {k: [round(a-b, 3) for a,b in zip(row, reference[k])] for k,row in perf[metric].items()}
(out / 'median-deltas.json').write_text(json.dumps({metric: delta}, indent=2))
print('Deltas against recorded medians', metric, delta)
PY
