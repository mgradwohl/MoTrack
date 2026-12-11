"""Compare two runs of motrack_fit_study (for example `main` and a branch), fit by fit.

    python -I -X utf8 tools/fit_study/compare.py BASE.tsv HEAD.tsv

"No worse than main" (the maintainer's merge gate for #426, 2026-12-08) means here that HEAD:

- gets no fit wrong that BASE does not get wrong;
- refuses no fit that BASE gets right (`Fitted`, not wrong), except where no finite rate is a minimum (the reference
  is a limit of infinitely fast growth or decay, or `unstorable`: lower sums of squares need values no double can
  store), which is counted separately;
- ends no fit that both get wrong further from the minimum than BASE by more than the rule's own allowance.

Both runs must come from the same study options on the same platform and toolchain (the data use the C library's
`exp`, `log`, `sin` and `cos`). The comparison fails, also with exit code 1, when a fit is in only one run, when a
fit's data differ (its minimum differs), when a study's summary line is missing, or when either run has a fit it
could not judge (`invalid`). Every change of status is counted by kind and study.
"""

import collections
import math
import sys

COLUMNS = 9


class StudyError(ValueError):
    pass


def read(path):
    fits, summaries, checks = {}, set(), 0
    with open(path, encoding="utf-8") as file:
        for number, line in enumerate(file, 1):
            line = line.rstrip("\n")
            if line.startswith("# check"):
                if not line.endswith(" ok"):
                    raise StudyError(f"{path}:{number}: the reference check failed")
                checks += 1
                continue
            if line.startswith("# "):
                summaries.add(line[2:].split(":", 1)[0])
                continue
            if not line.strip():
                continue
            fields = line.split("\t")
            if len(fields) != COLUMNS or fields[2] not in {"ok", "wrong", "invalid"}:
                raise StudyError(f"{path}:{number}: not a line of motrack_fit_study")
            if fields[0] in fits:
                raise StudyError(f"{path}:{number}: {fields[0]} is listed twice")
            fits[fields[0]] = {"status": fields[1], "verdict": fields[2], "minimum": fields[5],
                               "excess": float(fields[6]), "reference": fields[7], "allowed": float(fields[8])}
    if not checks or not fits:
        raise StudyError(f"{path}: no reference check or no fit; not a run of motrack_fit_study")
    studies = {fit_id.split("/", 1)[0] for fit_id in fits}
    if studies - summaries:
        raise StudyError(f"{path}: no summary line for {sorted(studies - summaries)}; the run did not finish")
    return fits


def further_than(excess):
    return math.inf if math.isnan(excess) else excess


def main(base_path, head_path):
    try:
        base, head = read(base_path), read(head_path)
    except (OSError, StudyError, ValueError) as error:
        print(error)
        return 1
    problems = []
    only = sorted(set(base) ^ set(head))
    if only:
        problems.append(f"{len(only)} fits are in only one run, for example {only[:3]}")
    studies = collections.defaultdict(collections.Counter)
    regressions = []
    for fit_id in sorted(set(base) & set(head)):
        b, h = base[fit_id], head[fit_id]
        if b["minimum"] != h["minimum"]:
            problems.append(f"{fit_id}: the runs fitted different data (minimum {b['minimum']} vs {h['minimum']})")
            continue
        if "invalid" in (b["verdict"], h["verdict"]):
            problems.append(f"{fit_id}: the study could not judge this fit (non-finite data or no reference)")
            continue
        counter = studies[fit_id.split("/", 1)[0]]
        counter["fits"] += 1
        for name, run in (("base", b), ("head", h)):
            counter[f"{name} Fitted"] += run["status"] == "Fitted"
            counter[f"{name} wrong"] += run["verdict"] == "wrong"
        base_right = b["status"] == "Fitted" and b["verdict"] == "ok"
        if h["verdict"] == "wrong" and b["verdict"] != "wrong":
            counter["newly wrong"] += 1
            regressions.append((fit_id, "newly wrong", b, h))
        elif h["verdict"] == "wrong" and not (h["excess"] <= further_than(b["excess"]) + h["allowed"]):
            # A NaN excess (a `Fitted` curve that is not finite) is furthest: as HEAD's it fails, as BASE's it passes.
            counter["wrong and further"] += 1
            regressions.append((fit_id, "wrong in both, further from the minimum", b, h))
        elif base_right and h["status"] != "Fitted" and h["reference"] in ("limit", "unstorable"):
            # No finite rate that doubles can store is a minimum: refusing is right, and BASE's `Fitted` is only near
            # the limit or the edge of what doubles can store.
            counter["refused, no finite minimum"] += 1
        elif base_right and h["status"] != "Fitted":
            counter["right Fitted refused"] += 1
            regressions.append((fit_id, f"refused as {h['status']}", b, h))
        if b["verdict"] == "wrong" and h["verdict"] != "wrong":
            counter["wrong fixed"] += 1
        if b["status"] != h["status"]:
            counter[f"{b['status']} -> {h['status']}"] += 1
    for study, counter in sorted(studies.items()):
        print(f"{study}: {counter['fits']} fits")
        print(f"  base: {counter['base Fitted']} Fitted, {counter['base wrong']} wrong")
        print(f"  head: {counter['head Fitted']} Fitted, {counter['head wrong']} wrong")
        print(f"  wrong fixed {counter['wrong fixed']}, newly wrong {counter['newly wrong']}, "
              f"wrong and further {counter['wrong and further']}, right Fitted refused {counter['right Fitted refused']}, "
              f"refused with no finite minimum {counter['refused, no finite minimum']}")
        changes = {k: v for k, v in counter.items() if "->" in k}
        for change, count in sorted(changes.items(), key=lambda item: -item[1]):
            print(f"  {change}: {count}")
    print(f"{len(regressions)} fits are worse in head:")
    for fit_id, kind, b, h in regressions:
        print(f"  {fit_id}: {kind} (base {b['status']}/{b['verdict']} excess {b['excess']:g}, "
              f"head {h['status']}/{h['verdict']} excess {h['excess']:g})")
    for problem in problems[:20]:
        print(f"invalid comparison: {problem}")
    if len(problems) > 20:
        print(f"invalid comparison: {len(problems) - 20} more")
    return 1 if regressions or problems else 0


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    sys.exit(main(sys.argv[1], sys.argv[2]))
