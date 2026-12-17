"""Offline release policy controls. Synthetic evidence only, no signer or GitHub access."""
# SPDX-License-Identifier: AGPL-3.0-or-later
import copy
import hashlib
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/ci"))
import ci_gate
import job_plan

# These inputs represent independent trusted reads, never assertions supplied
# by an artifact under review. Values are synthetic and confer no authority.
IDENTITY = dict(repository_id=123, workflow_id=456, workflow=".github/workflows/ci.yml",
                workflow_digest="trusted-policy", ref="refs/heads/main", event="push",
                head="a" * 40, tree="b" * 40, run=12, attempt=2, policy="approved",
                submodules={"keel": "c" * 40, "wamr": "d" * 40},
                dependencies="locked", config="reviewed-release-map")
LEGS = {"linux-gcc", "linux-clang", "linux-arm64", "darwin-arm64"}
ASSETS = {"binary", "platform", "sbom", "build-env"}
PLAN = {key: key in ("lint", "full_all") for key in job_plan.KNOWN_PLAN_KEYS}


def acceptable(e, stage):
    # Pre-sign and publish have different evidence dependencies.
    if stage not in ("platform", "release", "publish"):
        return False
    if e.get("identity") != IDENTITY or e.get("tag_commit") != IDENTITY["head"]:
        return False
    if e.get("plan") != PLAN or e.get("aggregate") != "success":
        return False
    if any(e.get(k) is not True for k in ("trusted", "current", "complete", "authorized")):
        return False
    jobs = e.get("jobs")
    if not isinstance(jobs, dict) or set(jobs) != set(job_plan.GROUP) - {"ci-success"}:
        return False
    if not all(isinstance(job, dict) for job in jobs.values()):
        return False
    skips = job_plan.allow_skip_jobs(PLAN, list(jobs), IDENTITY["event"])
    if ci_gate.evaluate(jobs, allow_skip=skips, require_present=("build", "types", "classify")):
        return False
    legs = e.get("legs")
    if not isinstance(legs, dict) or set(legs) != LEGS or any(v != "success" for v in legs.values()):
        return False
    assets = e.get("bytes")
    if not isinstance(assets, dict) or set(assets) != ({"platform"} if stage == "platform" else ASSETS):
        return False
    if any(not isinstance(b, bytes) or not b for b in assets.values()):
        return False
    calculated = {k: hashlib.sha256(v).hexdigest() for k, v in assets.items()}
    if calculated != e.get("hashes") or calculated != e.get("attested_subjects"):
        return False
    if e.get("hardening") is not True:
        return False
    if stage != "platform" and (e.get("platform_signature") is not True or e.get("sbom_bound") is not True):
        return False
    return stage != "publish" or all(e.get(k) is True for k in
                                     ("manifest_signature", "sigstore", "publish_approved"))


def fixture(stage):
    assets = {k: k.encode() for k in ({"platform"} if stage == "platform" else ASSETS)}
    hashes = {k: hashlib.sha256(v).hexdigest() for k, v in assets.items()}
    return dict(identity=copy.deepcopy(IDENTITY), tag_commit=IDENTITY["head"], plan=PLAN.copy(),
                aggregate="success", trusted=True, current=True, complete=True, authorized=True,
                jobs={j: {"result": "success"} for j in job_plan.GROUP if j != "ci-success"},
                legs=dict.fromkeys(LEGS, "success"), bytes=assets, hashes=hashes,
                attested_subjects=hashes.copy(), hardening=True, sbom_bound=True,
                platform_signature=True, manifest_signature=True, sigstore=True, publish_approved=True)


class Contract(unittest.TestCase):
    def test_stage_controls(self):
        for stage in ("platform", "release", "publish"):
            good = fixture(stage)
            self.assertTrue(acceptable(good, stage))
            for field in ("trusted", "current", "complete", "authorized", "hardening", "plan",
                          "jobs", "legs", "hashes", "attested_subjects", "aggregate", "tag_commit"):
                bad = good.copy()
                del bad[field]
                self.assertFalse(acceptable(bad, stage), (stage, field))
            for field in IDENTITY:
                bad = copy.deepcopy(good)
                bad["identity"][field] = "mismatch"
                self.assertFalse(acceptable(bad, stage), (stage, field))

    def test_no_green_aggregate_override(self):
        for result in ("skipped", "failure", "cancelled", "pending", None):
            e = fixture("publish")
            e["jobs"]["build"]["result"] = result
            self.assertFalse(acceptable(e, "publish"))
            e = fixture("publish")
            e["legs"]["linux-arm64"] = result
            self.assertFalse(acceptable(e, "publish"))
        for section in ("jobs", "legs", "bytes"):
            e = fixture("publish")
            e[section].popitem()
            self.assertFalse(acceptable(e, "publish"))

    def test_publication(self):
        for key in ("sbom_bound", "platform_signature", "manifest_signature",
                    "sigstore", "publish_approved"):
            e = fixture("publish")
            e[key] = False
            self.assertFalse(acceptable(e, "publish"), key)
        e = fixture("publish")
        e["bytes"]["binary"] = b"changed"
        self.assertFalse(acceptable(e, "publish"))
        e["hashes"]["binary"] = hashlib.sha256(b"changed").hexdigest()
        self.assertFalse(acceptable(e, "publish"))


if __name__ == "__main__":
    unittest.main()
