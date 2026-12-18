"""Finite ownership refinement of lifecycle_model.py. No runtime policy changes."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from itertools import product

FORMS = ("adopt", "asyncThen", "await", "borrowed", "chain", "finally",
         "forward", "race", "then")
# Models a normal fulfilled notification after an ordinary request abort.
# R = request, U = unrelated run, N = explicit one-shot notification.
# If U has also retired it has no independent right to run.


def deliver(owner, form, u_live, stopping, budget, fault=""):
    if stopping or not budget:
        return set()
    if owner == "N":
        return {"notify", "transaction"} if fault == "inherit" else {"notify"}
    if owner == "U":
        return {"ordinary"} if u_live else set()
    if fault == "promote-then" and form == "then":
        return {"ordinary"}
    if fault == "promote-await" and form == "await":
        return {"ordinary"}
    return set()


def check(fault=""):
    seen = set()
    count = 0
    for stopping, budget, live in product((False, True), repeat=3):
        for owner in ("R", "U", "N"):
            observations = set()
            for form in FORMS:
                count += 1
                effects = deliver(owner, form, live, stopping, budget, fault)
                observations.add(tuple(sorted(effects)))
                if stopping or not budget or owner == "R" or (owner == "U" and not live):
                    if effects:
                        return owner, form, effects
                if owner == "N" and effects - {"notify"}:
                    return owner, form, effects
                seen.update((owner, effect) for effect in effects)
            if len(observations) != 1:
                return owner, "syntax-dependent", observations
    if seen != {("N", "notify"), ("U", "ordinary")}:
        raise RuntimeError("no independent progress witness")
    print(count, "ownership combinations")


if __name__ == "__main__":
    if check():
        raise SystemExit("invalid model")
    for mutant in ("promote-then", "promote-await", "inherit"):
        witness = check(mutant)
        if witness is None:
            raise SystemExit("missed " + mutant)
        print(mutant, witness)
