"""Finite design model, independent of production code. One watched request."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from collections import deque
from typing import NamedTuple


class State(NamedTuple):
    terminal: str = "live"
    dead: bool = False
    txn: bool = True
    owner: str = "R"
    notice: str = "idle"
    settled: bool = False
    listener: int = 0
    reaction: int = 0
    resumed: bool = False
    worker: bool = True
    cleaned: bool = False
    released: bool = False
    shutdown: bool = False


def steps(s, fault):
    if s.worker:
        yield "native completion", s._replace(worker=False)
    if s.terminal == "live":
        for end in ("abort", "success", "failure", "shutdown"):
            yield end, s._replace(terminal=end, txn=False, dead=True, owner="-",
                                  shutdown=end == "shutdown",
                                  notice="schedule" if end == "abort" else "done")
        return
    if not s.shutdown:
        yield "shutdown", s._replace(shutdown=True, owner="-", notice="done")
    if s.notice == "schedule":
        yield "no timer", s._replace(notice="done")
        yield "enqueue", s._replace(notice="queued")
    if s.notice == "queued":
        yield "settle", s._replace(notice="settled", settled=True, owner="N",
                                   txn=fault == "inherit")
    if s.notice == "settled":
        for action in ("listener returns", "listener throws"):
            yield action, s._replace(listener=1, notice="drain")
        yield "budget", s._replace(notice="done", owner="-")
    if s.notice == "drain":
        yield "then", s._replace(reaction=2 if fault == "repeat" else 1,
                                 resumed=fault == "revive", notice="done", owner="-")
    if s.notice == "done" and not s.cleaned:
        yield "drop roots", s._replace(cleaned=True)
    if s.cleaned and not s.released and (not s.worker or fault == "early-free"):
        yield "release", s._replace(released=True)


def safe(s):
    return (s.dead == (s.terminal != "live") and s.txn == (s.owner == "R")
            and (not s.dead or (s.owner != "R" and not s.resumed))
            and (s.owner == "N") == (s.notice in ("settled", "drain"))
            and (not s.shutdown or s.notice == "done")
            and (not s.settled or s.terminal == "abort")
            and s.reaction <= s.listener <= int(s.settled)
            and (not s.cleaned or s.notice == "done")
            and (not s.released or (s.cleaned and not s.worker)))


def explore(fault=None):
    todo = deque([(State(), ())])
    seen = set()
    witnessed = set()
    while todo:
        s, path = todo.popleft()
        if not safe(s):
            return path
        if s in seen:
            continue
        seen.add(s)
        edges = list(steps(s, fault))
        if not edges and not s.released:
            raise RuntimeError("stuck", path)
        for label, target in edges:
            if target.shutdown and target.reaction > s.reaction:
                raise RuntimeError("late delivery", path)
            witnessed.add(label)
            todo.append((target, path + (label,)))
    if not {"listener throws", "listener returns", "then", "release", "budget",
            "no timer", "success", "failure", "shutdown"} <= witnessed:
        raise RuntimeError("missing edge")
    if not any(s.released and s.reaction and not s.shutdown for s in seen):
        raise RuntimeError("no successful delivery to release")
    if not any(s.shutdown and s.released and not s.settled and
               s.terminal == "abort" for s in seen):
        raise RuntimeError("no shutdown suppression")
    print(len(seen), "reachable states")


if __name__ == "__main__":
    if explore():
        raise SystemExit("unsafe design")
    for mutant in ("inherit", "repeat", "revive", "early-free"):
        trace = explore(mutant)
        if not trace:
            raise SystemExit("undetected " + mutant)
        print(mutant, " -> ".join(trace))
