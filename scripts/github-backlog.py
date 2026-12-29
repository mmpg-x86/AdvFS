#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Preview by default. Apply only to the AdvFS repository as its maintainer."""
import argparse
import csv
import json
from pathlib import Path
import subprocess

REPO = "mmpg-x86/AdvFS"
GOALS = {
    "Tru64 writes": "Complete writable Tru64 operations and filesystem repair.",
    "Validation": "Demonstrate recovery, compatibility and repeatable test results.",
    "Upstream readiness": "Prepare out-of-tree releases and Linux community review.",
}
ROADMAP = f"https://github.com/{REPO}/blob/main/docs/40_design/linux_production_roadmap.md"


def api(path, data=None):
    cmd = ["gh", "api", "--hostname", "github.com", path]
    if data is None:
        cmd.extend(["--paginate", "--slurp"])
        return [item for page in json.loads(subprocess.check_output(cmd)) for item in page]
    return json.loads(subprocess.check_output(cmd + ["--method", "POST", "--input", "-"],
                                              input=json.dumps(data).encode()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--apply", action="store_true")
    args = parser.parse_args()
    with (Path(__file__).resolve().parents[1] / "docs/process/backlog.tsv").open() as file:
        rows = list(csv.DictReader(file, delimiter="\t"))
    if not rows or len(set(r["title"] for r in rows)) != len(rows):
        parser.error("Missing or duplicate titles")
    for row in rows:
        if row["milestone"] not in GOALS or not row["acceptance"]:
            parser.error(str(row))
        print(row["milestone"], row["title"], sep=" / ")
    if not args.apply:
        return
    base = f"repos/{REPO}"
    def get(path):
        return json.loads(subprocess.check_output(["gh", "api", "--hostname", "github.com", path]))
    if get("user")["login"] != "mmpg-x86" or not get(base)["permissions"]["push"]:
        parser.error("Requires mmpg-x86 with write access to AdvFS")
    milestones = {m["title"]: m for m in api(base + "/milestones?state=all&per_page=100")}
    issues = {i["title"] for i in api(base + "/issues?state=all&per_page=100")
              if "pull_request" not in i}
    if any(milestones[name]["state"] == "closed" for name in GOALS if name in milestones):
        parser.error("Matching milestone already closed. Review before applying.")
    for name, description in GOALS.items():
        if name not in milestones:
            milestones[name] = api(base + "/milestones", dict(title=name, description=description))
            print(milestones[name]["html_url"])
    for row in rows:
        if row["title"] in issues:
            continue
        body = f"### Acceptance criteria\n\n{row['acceptance']}\n\n[Development roadmap]({ROADMAP})"
        item = api(base + "/issues", dict(title=row["title"], body=body,
                                          milestone=milestones[row["milestone"]]["number"]))
        print(item["html_url"])


if __name__ == "__main__":
    main()
