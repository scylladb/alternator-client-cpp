#!/usr/bin/env python3
# Copyright ScyllaDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Bind publication to a merged release PR and its existing successful validation."""

import argparse
import json
import os
from pathlib import Path
import re

from native_queue import (
    api,
    fetch,
    git,
    output,
    repository,
    require,
    sha,
    validate_diff,
)


WORKFLOW = ".github/workflows/release-pr.yml"


def validation_run(pr, run_id=None):
    prefix = "actions"
    if run_id is None:
        inventory = api(
            f"{prefix}/runs?event=pull_request&head_sha={sha(pr['head']['sha'])}&per_page=100"
        )
        require(
            inventory["total_count"] <= 100, "Validation run inventory is truncated."
        )
        runs = [run for run in inventory["workflow_runs"] if run["path"].split("@", 1)[0] == WORKFLOW]
        require(runs, "Release PR validation has not run on this head.")
        run_id = max(run["id"] for run in runs)
    workflow = api(f"{prefix}/runs/{run_id}")
    require(
        workflow["path"].split("@", 1)[0] == WORKFLOW
        and workflow["event"] == "pull_request"
        and workflow["status"] == "completed"
        and workflow["conclusion"] == "success"
        and workflow["head_sha"] == pr["head"]["sha"]
        and workflow["head_branch"] == pr["head"]["ref"]
        and workflow["repository"]["full_name"] == repository()
        and workflow["head_repository"]["full_name"] == repository(),
        "Release requires successful upstream Release PR validation on the exact head.",
    )
    jobs = api(
        f"{prefix}/runs/{run_id}/attempts/{workflow['run_attempt']}/jobs?per_page=100"
    )
    require(jobs["total_count"] <= 100, "Validation job inventory is truncated.")
    gates = [job for job in jobs["jobs"] if job["name"] == "Release PR validation"]
    require(
        len(gates) == 1
        and gates[0]["conclusion"] == "success"
        and gates[0]["head_sha"] == pr["head"]["sha"],
        "The release validation gate did not pass on the exact PR head.",
    )
    return workflow


def inspect(number, run_id=None):
    require(
        type(number) is int and number > 0, "A positive release PR number is required."
    )
    pr = api(f"pulls/{number}")
    require(
        pr["merged"]
        and pr["state"] == "closed"
        and pr["commits"] == 1
        and pr["base"]["ref"] == "main"
        and pr["head"]["repo"]["full_name"] == repository(),
        "Publication requires a merged, single-commit upstream release PR targeting main.",
    )
    head, landed = sha(pr["head"]["sha"]), sha(pr["merge_commit_sha"])
    git("fetch", "--no-tags", "origin", "+refs/heads/main:refs/remotes/origin/main")
    fetch(head)
    history = git(
        "rev-list", "--first-parent", "refs/remotes/origin/main"
    ).splitlines()
    require(
        landed in history, "The release must land on main's first-parent history."
    )
    parents = git("show", "-s", "--format=%P", landed).split()
    require(len(parents) == 1, "The landed release must be a single rebased commit.")
    version = validate_diff(parents[0], landed)
    require(pr["head"]["ref"] == "release/" + version, "Use a release/VERSION branch.")
    head_parents = git("show", "-s", "--format=%P", head).split()
    require(len(head_parents) == 1, "Release source must have a single parent.")
    require(head_parents[0] in history, "Release source must start from main.")
    require(
        validate_diff(head_parents[0], head) == version,
        "Release source metadata changed.",
    )
    tree = sha(git("rev-parse", head + "^{tree}"))
    require(
        tree == git("rev-parse", landed + "^{tree}"),
        "Landed source differs from the validated release PR tree.",
    )
    workflow = validation_run(pr, run_id)
    return {
        "schema": 1,
        "repository": repository(),
        "pr": number,
        "pr_head": head,
        "landed": landed,
        "tree": tree,
        "version": version,
        "producer_run": workflow["id"],
        "producer_attempt": workflow["run_attempt"],
    }


def requested_pr():
    require(
        os.environ["GITHUB_REF"] == "refs/heads/main", "Publish only from main."
    )
    event = os.environ["GITHUB_EVENT_NAME"]
    if event == "pull_request_target":
        payload = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text())
        require(
            payload["action"] == "closed" and payload["pull_request"]["merged"],
            "PR did not merge.",
        )
        return payload["number"]
    require(event == "workflow_dispatch", "Unsupported publication event.")
    value = os.environ.get("RELEASE_PR", "")
    require(
        re.fullmatch(r"[1-9][0-9]*", value), "A positive release PR number is required."
    )
    return int(value)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["handoff", "publish-input"])
    parser.add_argument("--input", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    number = requested_pr()
    if args.command == "handoff":
        info = inspect(number)
        args.output.mkdir(parents=True, exist_ok=False)
        (args.output / "candidate.json").write_text(
            json.dumps(info, sort_keys=True) + "\n"
        )
    else:
        original = json.loads((args.input / "candidate.json").read_text())
        require(original["pr"] == number, "Retained release PR changed.")
        info = inspect(number, original["producer_run"])
        require(info == original, "Retained validation attempt or source changed.")
    output(release=True, target=info["landed"], version=info["version"])


if __name__ == "__main__":
    main()
