"""Offline WPT shell qualification. No production API scores are inferred."""
# SPDX-License-Identifier: AGPL-3.0-or-later
import argparse
import collections
import hashlib
import json
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import time
import urllib.request

HERE = Path(__file__).resolve().parent
LOCK = json.loads((HERE / "upstream.json").read_text())
LIMIT = 1024 * 1024


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verify(root, fetch, decoder=False):
    hashes = LOCK["sha256"].copy()
    if decoder:
        hashes.update(DECODER["sha256"])
    for name, sha in hashes.items():
        target = root / name
        if fetch and not target.exists():
            url = f'https://raw.githubusercontent.com/web-platform-tests/wpt/{LOCK["revision"]}/{name}'
            with urllib.request.urlopen(url, timeout=30) as response:
                data = response.read(LIMIT + 1)
            if len(data) > LIMIT or hashlib.sha256(data).hexdigest() != sha:
                raise ValueError(f"download hash mismatch {name}")
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open("xb") as stream:
                stream.write(data)
        if target.stat().st_size > LIMIT or digest(target) != sha:
            raise ValueError(f"hash mismatch {name}")
    if digest(HERE / "WPT-LICENSE.md") != LOCK["sha256"]["LICENSE.md"]:
        raise ValueError("license mismatch")
    for path, case in LOCK["cases"].items():
        names = case["subtests"]
        if (not names or len(names) != len(set(names)) or case["variant"] != "shell"
                or len(names) != len(case["baseline"])):
            raise ValueError(f"invalid plan {path}")
        meta = [line for line in (root / path).read_text().splitlines()
                if line.startswith("// META:")]
        scripts = []
        for line in meta:
            if line.startswith("// META: script="):
                script = line.split("=", 1)[1]
                scripts.append(script[1:] if script.startswith("/") else str(Path(path).parent / script))
        if meta != case["metadata"] or scripts != case["scripts"]:
            raise ValueError(f"metadata changed {path}")
        for item in [path, *scripts]:
            if item not in LOCK["sha256"]:
                raise ValueError(f"unverified input {item}")


def classify(raw, names):
    if raw["exit"] == "timeout":
        return "timeout"
    if raw["exit"] == 4 and raw["stderr"].startswith("Unhandled promises:"):
        return "unhandled-rejection"
    if raw["exit"] == 3:
        return "exception"
    if raw["exit"] != 0 or raw["stderr"]:
        return "host-error"
    try:
        results = raw["results"]
        completions = raw["completions"]
        if len(completions) != 1:
            return "completion"
        final = completions[0]
        if final["status"] != 0:
            return "harness-error"
        if not names or len(set(names)) != len(names):
            return "invalid-plan"
        if [t[0] for t in final["tests"]] != names:
            return "denominator"
        if sorted([n, s] for n, s, msg in results) != sorted(final["tests"]):
            return "denominator"
        states = {s for _, s, _ in results}
        if not states <= {0, 1, 2, 3, 4}:
            return "host-error"
        for code, label in [(2, "timeout"), (3, "not-run"), (4, "skipped"), (1, "failed")]:
            if code in states:
                return label
        return "passed"
    except (ValueError, KeyError, TypeError, IndexError):
        return "invalid-report"


def execute(host, root, paths, names, timeout=10):
    start = time.monotonic()
    # The host emits one bounded snapshot. Never accept stdout from an
    # interrupted VM as a successful completion.
    command = [host, root / "resources/testharness.js", HERE / "report.js", *paths]
    try:
        p = subprocess.run(command, capture_output=True, timeout=timeout)
        raw = {"exit": p.returncode, "stderr": p.stderr[:4096].decode(errors="replace")}
        if len(p.stdout) <= LIMIT:
            try:
                body = json.loads(p.stdout)
                raw.update(results=body["results"], completions=body["completions"])
            except (ValueError, TypeError, KeyError):
                raw["invalid"] = True
    except subprocess.TimeoutExpired:
        raw = {"exit": "timeout"}
    raw["outcome"] = classify(raw, names)
    raw["elapsed_ms"] = round(1000 * (time.monotonic() - start), 3)
    return raw


def expectation(outcome, name, result, rule, issues):
    # A tracked assertion is the only allowed xfail. Never hide a crash,
    # rejection, omitted test or a different exception from the same test.
    if not rule:
        return "pass" if outcome == "passed" else "unexpected"
    if (rule.get("issue") not in issues or name != rule.get("name")
            or not rule.get("message")):
        return "invalid-xfail"
    if outcome == "passed":
        return "unexpected-pass"
    if outcome == "failed" and result == [name, 1, rule["message"]]:
        return "expected-failure"
    return "unexpected"


def input_controls(root):
    """Test rejection without changing the user-supplied upstream tree."""
    out = {}
    with tempfile.TemporaryDirectory() as temp:
        cache = Path(temp)
        for name in LOCK["sha256"]:
            (cache / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(root / name, cache / name)
        verify(cache, False)
        helper = cache / "common/sab.js"
        helper.unlink()
        for name, error in [("missing-helper", FileNotFoundError), ("corrupt-helper", ValueError)]:
            if name == "corrupt-helper":
                helper.write_text("invalid")
            rejected = False
            try:
                verify(cache, False)
            except error:
                rejected = True
            out[name] = {"expected": True, "actual": rejected}
    return out


def controls(host, root):
    ok = 'test(()=>assert_equals(2+2,4),"case");'
    failure = 'test(()=>assert_equals(1,2),"case");'
    probes = {
        "sync": (ok, "passed"),
        "async": ('promise_test(async()=>{await 0;assert_true(true)},"case")', "passed"),
        "handled": (ok + 'let p=Promise.reject(1);Promise.resolve().then(()=>p.catch(()=>{}))', "passed"),
        "assertion": (failure, "failed"),
        "exception": (ok + 'throw Error("top")', "exception"),
        "test-exception": ('test(()=>{throw Error("inside")},"case")', "failed"),
        "unhandled": (ok + '(async()=>{await 0;throw Error("late")})()', "unhandled-rejection"),
        "callback": ('async_test(t=>{Promise.resolve().then(t.step_func_done(()=>assert_true(false)))},"case")', "failed"),
        "promise": ('promise_test(async()=>{await 0;throw Error("async")},"case")', "failed"),
        "missing-completion": (ok + 'async_test("pending")', "completion"),
        "timeout": ('for(;;){}', "timeout"),
        "skipped": ('test(()=>assert_implements_optional(false,"skip"),"case")', "skipped"),
        "unexecuted": (ok, "denominator"),
        "duplicate": (ok + ok, "harness-error"),
    }
    out = input_controls(root)
    with tempfile.TemporaryDirectory() as temp:
        f = Path(temp) / "control.js"
        for label, (source, wanted) in probes.items():
            f.write_text(source)
            names = ["case", "pending"] if label in ("unexecuted", "missing-completion") else ["case"]
            raw = execute(host, root, [f], names, 0.04 if label == "timeout" else 10)
            out[label] = {"expected": wanted, "actual": raw["outcome"], "raw": raw}
    fixture = {"issue": "CONTROL-1", "name": "case", "message": "assert_equals: expected 2 but got 1"}
    for label, source, rule, wanted in [
        ("expected-failure", "assertion", fixture, "expected-failure"),
        ("wrong-error", "test-exception", fixture, "unexpected"),
        ("wrong-name", "assertion", dict(fixture, name="other"), "invalid-xfail"),
        ("no-issue", "assertion", dict(fixture, issue=""), "invalid-xfail"),
        ("unexpected-pass", "sync", fixture, "unexpected-pass"),
        ("xfail-timeout", "timeout", fixture, "unexpected"),
    ]:
        raw = out[source]["raw"]
        result = (raw.get("results") or [None])[0]
        actual = expectation(raw["outcome"], "case", result, rule, {"CONTROL-1"})
        out[label] = {"expected": wanted, "actual": actual}
    # Report corruption must also fail when the process itself returned 0.
    valid = out["sync"]["raw"]
    if len(valid.get("completions", [])) != 1:
        return out
    final = valid["completions"][0]
    for label, change, wanted in [
        ("missing-result", {"results": []}, "denominator"),
        ("missing-done", {"completions": []}, "completion"),
        ("double-done", {"completions": [final, final]}, "completion"),
        ("wrong-status", {"results": [["case", 1, "bad"]]}, "denominator"),
        ("not-run", {"results": [["case", 3, ""]],
                     "completions": [dict(final, tests=[["case", 3]])]}, "not-run"),
        ("empty", {"results": [], "completions": [dict(final, tests=[])]}, "denominator"),
        ("abnormal-exit", {"exit": -9}, "host-error"),
    ]:
        out[label] = {"expected": wanted, "actual": classify(dict(valid, **change), ["case"])}
    return out


def scope_checks(binary):
    # Source units, expected global VALUE reads, feature candidates only.
    units = [
        ("decoder", "js", "new TextDecoder()", ["TextDecoder"], []),
        ("shadow decoder", "js", "function f(TextDecoder){new TextDecoder()}", [], []),
        ("direct", "js", "fetch(url)", ["fetch", "url"], ["http-client"]),
        ("unannotated", "js", "const f=fetch; f(url)", ["fetch", "url"], ["http-client"]),
        ("shadow", "js", "function f(fetch){fetch(url)}", ["url"], []),
        ("import", "js", 'import {fetch as get} from "./u.js"; get(u)', ["u"], []),
        ("dependency", "js", 'export function get(u){return fetch(u)}', ["fetch"], ["http-client"]),
        ("imported crypto", "js", 'import {crypto} from "hull:crypto";crypto.random(4)', [], []),
        ("property", "js", 'obj.fetch("crypto") /* fetch() */', ["obj"], []),
        ("dynamic", "js", "globalThis[key](u)", ["globalThis", "key", "u"], ["unknown"]),
        ("member", "js", "globalThis.fetch(u)", ["globalThis", "u"], ["unknown"]),
        ("types", "ts", "type T = typeof fetch; crypto.subtle.digest('SHA-256', data)",
         ["crypto", "data"], ["crypto"]),
        ("ts alias", "ts", "type T = typeof fetch; const f: T = fetch; f(x)",
         ["fetch", "x"], ["http-client"]),
        ("invalid", "js", "const =", [], ["unknown"]),
    ]
    report = {}
    for label, lang, src, expected, features in units:
        output = subprocess.check_output([binary, lang, src], timeout=10)
        unit, scope = [json.loads(line)["result"] for line in output.splitlines()]
        valid = unit["status"] == "analyzed" and scope["ok"] and not unit["diagnostics"]
        reads = [r for r in scope["refs"] if r["kind"] == "global" and r["access"] == "read"]
        names = [r["name"] for r in reads]
        offsets = all(src.encode()[r["range"]["start"]-1:r["range"]["stop"]-1].decode()
                      == r["name"] for r in reads)
        candidates = {"fetch": "http-client", "crypto": "crypto", "globalThis": "unknown"}
        found = [candidates[n] for n in names if n in candidates] if valid else ["unknown"]
        ok = (unit["unit_id"] == 1 and offsets and names == expected and found == features
              and valid == (label != "invalid")
              and not any(d["annotations"] for d in unit["declarations"]))
        report[label] = {"ok": ok, "reads": reads, "candidates": found, "status": unit["status"]}
    return report


def encoder_case(name, status, message):
    # Independent profile adjudication. Keep the locked negative baseline
    # and every original result, even a TypeError caught inside the fixture.
    if "SharedArrayBuffer" in name:
        if name == "Invalid encodeInto() destination: SharedArrayBuffer":
            # createBuffer throws inside assert_throws_js before the method.
            return "infrastructure" if status == 0 else "unexpected"
        return "infrastructure" if status == 1 and message == "not a function" else "unexpected"
    if name.startswith("Encoding argument supported for decode:"):
        return "unsupported" if status == 1 and message == "'TextDecoder' is not defined" else "unexpected"
    if name.startswith(("USVString handling:", "encodeInto() leaves the destination")):
        return "infrastructure" if status == 1 and message == "'TextDecoder' is not defined" else "unexpected"
    if name == "encodeInto() and a detached output buffer":
        return "infrastructure" if status == 1 and message == "'MessageChannel' is not defined" else "unexpected"
    return "pass" if status == 0 else "unexpected"


DECODER = json.loads((HERE / "decoder.json").read_text())


def decoder_suite(host, root, report):
    if DECODER["revision"] != LOCK["revision"]:
        raise ValueError("decoder WPT revision mismatch")
    report["decoder_sha256"] = digest(HERE / "decoder.json")
    files = report["decoder_files"] = {}
    counts = collections.Counter()
    for path, plan in DECODER["cases"].items():
        names = list(plan["subtests"])
        sources = [*plan["scripts"], path]
        if any(s not in DECODER["sha256"] and s not in LOCK["sha256"] for s in sources):
            raise ValueError("unverified decoder input")
        raw = execute(host, root, [root / s for s in sources], names)
        cases = dict.fromkeys(names, "unexecuted")
        files[path] = {"raw": raw, "classification": cases}
        if raw["outcome"] in ("passed", "failed"):
            for name, status, message in raw["results"]:
                expected = plan["subtests"][name]
                cases[name] = "unexpected"
                if expected == "pass" and status == 0:
                    cases[name] = "pass"
                elif (expected == "legacy" and status == 1 and
                      (message == "Expected a UTF-8 label" or
                       "RangeError: Expected a UTF-8 label" in message)):
                    cases[name] = "unsupported"
                elif expected == "shared" and status == 1 and message == "not a function":
                    cases[name] = "infrastructure"
        counts.update(cases.values())
    report["decoder_counts"] = dict(counts)
    report["decoder_planned"] = sum(counts.values())
    fixture = HERE / "text_decoder.js"
    report["decoder_controls_sha256"] = digest(fixture)
    controls = report["decoder_controls"] = execute(host, root, [fixture], [
        "decoder brand and conversion order", "decoder splits and recovery",
        "decoder private views and detachment"])
    if controls["outcome"] != "passed" or counts != {
            "pass": 64, "unsupported": 350, "infrastructure": 7}:
        raise ValueError("decoder qualification failed")


def suite(host, root, results, encoder=False, decoder=False):
    # The locked list is the denominator even if a process or callback fails.
    for path, plan in LOCK["cases"].items():
        names = plan["subtests"]
        raw = execute(host, root, [root / s for s in [*plan["scripts"], path]], names)
        entry = results[path]
        entry["raw"] = raw
        if raw["outcome"] not in ("passed", "failed"):
            entry["error"] = raw["outcome"]
            continue
        by_name = {r[0]: r for r in raw["results"]}
        for index, name in enumerate(names):
            _, status, message = by_name[name]
            if decoder and name.startswith("Encoding argument supported for decode:"):
                expected = ("pass" if name.endswith(": UTF-8") and status == 0 else
                            "unsupported" if not name.endswith(": UTF-8") and status == 1
                            and message == "Expected a UTF-8 label" else "unexpected")
                entry["classification"][index] = expected
                continue
            if encoder and decoder and name.startswith(("USVString handling:", "encodeInto() leaves")):
                entry["classification"][index] = "pass" if status == 0 else "unexpected"
                continue
            if encoder:
                entry["classification"][index] = encoder_case(name, status, message)
                continue
            expected = plan["baseline"][index]
            # No production API exists in W1. Any change to the precise
            # negative baseline is a review event, including a new pass.
            if expected == "pass" or isinstance(expected, dict):
                outcome = "passed" if status == 0 else "failed"
                rule = None if expected == "pass" else expected
                entry["classification"][index] = expectation(
                    outcome, name, by_name[name], rule, LOCK["issues"])
                continue
            kind = "infrastructure" if expected == "helper" else "unsupported"
            matches = message == LOCK["diagnostics"][expected]
            if status != 1 or not matches:
                kind = "unexpected"
            entry["classification"][index] = kind


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--text-decoder", action="store_true")
    parser.add_argument("--text-encoder", action="store_true")
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--source-revision", help="commit of an isolated source export")
    parser.add_argument("--fetch", action="store_true", help="populate an external cache")
    parser.add_argument("--build", type=Path, default=Path("build"))
    parser.add_argument("--output", type=Path, default=Path("build/web-results.json"))
    args = parser.parse_args()
    host = args.build / "web_host"
    root = args.root
    report = {
        "schema": 1, "platform": platform.platform(), "arch": platform.machine(),
        "upstream": LOCK["revision"], "lock_sha256": digest(HERE / "upstream.json"),
        "variant": "adapted-shell", "profile": "W0", "qualified_api_claims": [],
        "files": {p: {"classification": ["unexecuted"] * len(case["subtests"])}
                  for p, case in LOCK["cases"].items()},
    }
    if args.text_encoder:
        report["profile"] = "fixed-private-text-encoder-1"
    try:
        verify(root, args.fetch, args.text_decoder)
        report["hull"] = subprocess.check_output(["git", "rev-parse", "HEAD"],
            text=True, stderr=subprocess.DEVNULL).strip() if Path(".git").exists() else args.source_revision or "source-export"
        report["inputs"] = LOCK["sha256"]
        report["driver_sha256"] = digest(HERE / "run.py")
        report["host_sha256"] = digest(host)
        report["scope_sha256"] = digest(args.build / "web_scope")
        report["adapter_sha256"] = digest(HERE / "report.js")
        report["controls"] = checks = controls(host, root)
        if any(c["actual"] != c["expected"] for c in checks.values()):
            raise ValueError("control mismatch, API run withheld")
        report["scope"] = scope_checks(args.build / "web_scope")
        if not all(v["ok"] for v in report["scope"].values()):
            raise ValueError("unit reference contract mismatch")
        report["signal"] = {mode: json.loads(subprocess.check_output([host, "--" + mode], timeout=10))
                            for mode in ["live", "abandon"]}
        if report["signal"] != {"live": {"hit": 1, "settled": True},
                                "abandon": {"hit": 0, "settled": True}}:
            raise ValueError("W0 cancellation observation changed, review baseline")
        suite(host, root, report["files"], args.text_encoder, args.text_decoder)
        if args.text_decoder:
            report["profile"] = "fixed-private-text-" + ("codecs" if args.text_encoder else "decoder") + "-1"
            decoder_suite(host, root, report)
        if args.text_encoder:
            fixture = HERE / "text_encoder.js"
            report["supplement_sha256"] = digest(fixture)
            # The four local controls take ~19.3 s on instrumented Linux
            # ARM64. Leave all upstream cases and timeout controls unchanged.
            limit = 10
            if platform.system() == "Linux" and platform.machine() == "aarch64" and shutil.which("nm"):
                symbols = subprocess.run(["nm", "-u", host], capture_output=True, timeout=10)
                if (symbols.returncode == 0 and b"__asan_init" in symbols.stdout
                        and b"__ubsan_handle_" in symbols.stdout):
                    limit = 30
            report["supplement_timeout_seconds"] = limit
            supplement = report["supplement"] = execute(host, root, [fixture], [
                "construction and brand", "conversion and exception order",
                "all scalar boundaries and untouched guards", "fixed private stores and detachment"],
                timeout=limit)
            if supplement["outcome"] != "passed":
                raise ValueError("TextEncoder controls failed")
    except (OSError, ValueError, KeyError, TypeError, IndexError, subprocess.SubprocessError) as e:
        report["error"] = str(e)
    counts = collections.Counter(x for f in report["files"].values() for x in f["classification"])
    report["counts"] = dict(counts)
    report["planned"] = sum(counts.values())
    accepted = {"pass", "expected-failure", "unsupported", "infrastructure"}
    ok = ("error" not in report and set(counts) <= accepted and report["planned"] > 0
          and report["planned"] == LOCK["expected"]["subtests"]
          and len(report["files"]) == LOCK["expected"]["files"])
    if args.text_decoder:
        expected = ({"pass": 104, "infrastructure": 56, "unsupported": 38} if args.text_encoder else
                    {"pass": 1, "infrastructure": 12, "unsupported": 185})
        ok = ok and counts == expected
        report["profile_accounted"] = ok
    elif args.text_encoder:
        ok = ok and counts == {"pass": 96, "infrastructure": 63, "unsupported": 39}
        report["profile_accounted"] = ok
    else:
        report["baseline_reproduced"] = ok
    args.output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    print(args.output, counts, report.get("error", ""), "inventory accounted" if ok else "review required")
    return int(not ok)


if __name__ == "__main__":
    raise SystemExit(main())
