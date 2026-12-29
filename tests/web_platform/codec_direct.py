#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Diagnostic variant of the pinned codec suites. Keep original results separate."""
import argparse
from collections import Counter
import json
from pathlib import Path
import runpy
import tempfile


def adapt(source):
    old = "new MessageChannel().port1.postMessage(buffer, [buffer]);"
    if source.count(old) != 1:
        raise ValueError("unexpected transfer fixture")
    return source.replace(old, """structuredClone(buffer, {transfer:[buffer]});
  assert_true(buffer.detached);""")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("runner", "root", "host", "baseline", "output"):
        parser.add_argument(key, type=Path)
    args = parser.parse_args()
    api = runpy.run_path(str(args.runner))
    api["verify"](args.root, False, True)
    baseline = json.loads(args.baseline.read_text())
    report = {"revision": api["LOCK"]["revision"], "host": api["digest"](args.host),
              "variant": "direct constructors and structuredClone transfer", "files": {}}
    if (baseline["host"] != report["host"] or baseline["revision"] != report["revision"]
            or api["DECODER"]["revision"] != report["revision"]):
        raise ValueError("baseline identity mismatch")
    with tempfile.TemporaryDirectory() as directory:
        helper = Path(directory) / "direct.js"
        helper.write_text("""const createBuffer = (type, length, opts) => {
    if (type === 'ArrayBuffer') return new ArrayBuffer(length, opts);
    if (type === 'SharedArrayBuffer') return new SharedArrayBuffer(length, opts);
    throw new TypeError('unexpected buffer type');
};""")
        report["helper_sha256"] = api["digest"](helper)
        for group, plan in [("encoder", api["LOCK"]), ("decoder", api["DECODER"])]:
            counts = Counter()
            for path, case in plan["cases"].items():
                names = list(case["subtests"])
                base = baseline[group + "_files"][path]
                previous = base["classification"]
                if isinstance(previous, list):
                    previous = dict(zip(names, previous, strict=True))
                if set(previous) != set(names) or api["classify"](base["raw"], names) not in ("passed", "failed"):
                    raise ValueError("incomplete baseline " + path)
                if "infrastructure" not in previous.values():
                    counts.update(previous.values())
                    continue
                sources = [*case["scripts"], path]
                for src in sources:
                    if src not in plan["sha256"] and src not in api["LOCK"]["sha256"]:
                        raise ValueError("unverified input " + src)
                scripts = [helper if s == "common/sab.js" else args.root / s for s in sources]
                if path == "encoding/encodeInto.any.js":
                    adapted = Path(directory) / "encodeInto.js"
                    adapted.write_text(adapt(scripts[-1].read_text()))
                    report["transfer_sha256"] = api["digest"](adapted)
                    scripts[-1] = adapted
                raw = api["execute"](args.host.resolve(), args.root, scripts, names, 60)
                if raw["outcome"] not in ("passed", "failed"):
                    raise ValueError(f"{path}: {raw['outcome']}")
                original = {name: (status, msg) for name, status, msg in base["raw"]["results"]}
                changed = {}
                for name, status, msg in raw["results"]:
                    if previous[name] != "infrastructure":
                        if original[name] != (status, msg):
                            raise ValueError("unrelated result changed " + name)
                        counts[previous[name]] += 1
                        continue
                    if status == 0:
                        result = "pass"
                    elif "SharedArrayBuffer" in name and msg == "ArrayBuffer object expected":
                        result = "shared-rejected"
                    else:
                        result = "unexpected"
                    changed[name] = result
                    counts[result] += 1
                report["files"][path] = {"raw": raw, "reclassified": changed}
            report[group] = dict(counts)
            print(group, dict(counts))
    args.output.write_text(json.dumps(report, indent=2) + "\n")
    if any(report[k].get("unexpected") for k in ("encoder", "decoder")):
        raise SystemExit("inspect unexpected diagnostics")


if __name__ == "__main__":
    main()
