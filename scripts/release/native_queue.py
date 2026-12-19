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

"""Prepare version-only release PRs and inspect optional native queue entries."""

import argparse
import json
import os
from pathlib import Path
import re
import sys

import lifecycle as release

REPOSITORY = "scylladb/alternator-client-cpp"
require = release.require


def git(*args):
    return release.git(*args).decode().strip()


def api(endpoint, *args):
    return release.api(repository(), endpoint, *args)


def repository():
    require(os.environ.get("GITHUB_REPOSITORY") == REPOSITORY, "Release requires the upstream repository")
    return REPOSITORY


def sha(value):
    require(isinstance(value, str) and re.fullmatch(release.OID, value), "Expected a full lowercase object SHA")
    return value


def output(**values):
    for key, value in values.items():
        value = str(value).lower() if isinstance(value, bool) else str(value)
        print(f"{key}={value}")
        if os.environ.get("GITHUB_OUTPUT"):
            with Path(os.environ["GITHUB_OUTPUT"]).open("a") as stream:
                stream.write(f"{key}={value}\n")


def event(name):
    repository()
    require(os.environ.get("GITHUB_EVENT_NAME") == name, "Unexpected workflow event")
    return json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text())


def fetch(ref):
    git("fetch", "--no-tags", "origin", ref)


def source_version(ref):
    sha(ref)
    require(git("ls-tree", ref, "VERSION").startswith("100644 blob "), "VERSION must be a regular file")
    value = release.git("show", ref + ":VERSION").decode()
    require(re.fullmatch(release.STABLE + r"(-SNAPSHOT)?\n", value), "Invalid source VERSION")
    return value.rstrip("\n")


def validate_diff(base, head):
    value, previous = source_version(head), source_version(base)
    require(release.version(value) >= release.version(previous.removesuffix("-SNAPSHOT"))
            and value != previous, "Release version must advance VERSION")
    require(git("diff", "--name-status", "--no-renames", base, head).splitlines() == ["M\tVERSION"],
            "Release PRs may change only the regular VERSION file")
    return value


def prepare(value):
    release.version(value)
    require(not git("status", "--porcelain"), "Prepare a release from a clean checkout")
    base = git("rev-parse", "HEAD")
    fetch("refs/heads/main")
    require(git("rev-parse", "FETCH_HEAD") == base, "Prepare from current main")
    previous = source_version(base)
    require(value != previous and release.version(value) >= release.version(previous.removesuffix("-SNAPSHOT")),
            "Release version must advance VERSION")
    Path("VERSION").write_text(value + "\n")


def pr():
    payload = event("pull_request")
    source = payload["pull_request"]
    require(source["base"]["ref"] == "main" and source["head"]["repo"]["full_name"] == repository()
            and source["commits"] == 1, "Use a single-commit upstream release PR against main")
    base, head = sha(source["base"]["sha"]), sha(source["head"]["sha"])
    fetch(head)
    require(git("show", "-s", "--format=%P", head) == base, "Release source must start from current main")
    value = validate_diff(base, head)
    require(source["head"]["ref"] == "release/" + value, "Use a release/VERSION branch")
    fetch(f"refs/pull/{payload['number']}/merge")
    require(git("rev-parse", "FETCH_HEAD^{tree}") == git("rev-parse", head + "^{tree}"),
            "PR merge tree differs from the release head; update the release branch")
    output(version=value, target=head)


def queue():
    group = event("merge_group")["merge_group"]
    require(group["base_ref"] == "refs/heads/main", "Unexpected queue target")
    base, head = sha(group["base_sha"]), sha(group["head_sha"])
    require(head == os.environ["GITHUB_SHA"] == git("rev-parse", "HEAD"), "Queue checkout changed")
    git("merge-base", "--is-ancestor", base, head)
    value = source_version(head)
    if source_version(base) == value or value.endswith("-SNAPSHOT"):
        output(release=False, target=head)
        return
    value = validate_diff(base, head)
    match = re.fullmatch(r"refs/heads/gh-readonly-queue/main/pr-([1-9][0-9]*)(?:-[0-9a-f]+)?", group["head_ref"])
    require(match, "Use one release PR per queue group")
    source = api(f"pulls/{match[1]}")
    require(source["state"] == "open" and source["base"]["ref"] == "main"
            and source["head"]["repo"]["full_name"] == repository()
            and source["head"]["ref"] == "release/" + value and source["commits"] == 1,
            "Queued release PR identity changed")
    pr_head = sha(source["head"]["sha"])
    fetch(pr_head)
    require(git("merge-tree", "--write-tree", base, pr_head) == git("rev-parse", head + "^{tree}"),
            "Queue tree differs from the single release PR")
    require(git("rev-parse", head + "^{tree}") == git("rev-parse", pr_head + "^{tree}"),
            "Queue tree differs from the validated PR head; update the release branch")
    checks = api(f"commits/{pr_head}/check-runs?per_page=100&filter=latest")
    require(checks["total_count"] == len(checks["check_runs"]) <= 100, "PR check inventory is truncated")
    require(any(check["name"] == "Release PR validation" and check["conclusion"] == "success"
                and check["head_sha"] == pr_head and check["app"]["slug"] == "github-actions"
                for check in checks["check_runs"]),
            "Release PR validation must pass on the exact PR head")
    output(release=True, version=value, target=head)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["prepare", "pr", "queue"])
    parser.add_argument("--version")
    args = parser.parse_args()
    try:
        if args.command == "prepare":
            prepare(args.version)
        else:
            globals()[args.command]()
        return 0
    except release.ReleaseError as error:
        print(str(error), file=sys.stderr)
        return 1
    except Exception as error:
        print(f"Release metadata validation failed ({type(error).__name__}); inspect source and run logs.", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
