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

"""Read-only deployment protection checks and administrator rollout verification."""

import argparse
import json
import os
import re
import subprocess
import sys

import tag_rules

APPROVAL_TEAM = 8797733
VARIABLES = {"RELEASE_APP_ID", "RELEASE_TAG_CREATION_RULESET_ID", "RELEASE_TAG_IMMUTABLE_RULESET_ID"}
SECRETS = {"RELEASE_APP_PRIVATE_KEY", "GPG_PRIVATE_KEY", "GPG_PASSPHRASE"}


class ReadinessError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise ReadinessError(message)


def api(repository, endpoint, *arguments):
    require(re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository), "Expected OWNER/REPOSITORY")
    env = dict(os.environ)
    # The publishing App has no Actions permission. Keep policy reads on the
    # separate read-only workflow token, without changing publication credentials.
    if "RELEASE_READINESS_TOKEN" in env:
        require(bool(env["RELEASE_READINESS_TOKEN"]), "Read-only readiness token is missing")
        env["GH_TOKEN"] = env["RELEASE_READINESS_TOKEN"]
    result = subprocess.run(["gh", "api", f"repos/{repository}/{endpoint}", *arguments],
                            env=env, capture_output=True, text=True, timeout=60, check=True)
    return json.loads(result.stdout)


def items(repository, endpoint, key):
    pages = api(repository, endpoint, "--paginate", "--slurp")
    require(isinstance(pages, list) and bool(pages), "Invalid paginated readiness response")
    require(all(isinstance(page, dict) and isinstance(page.get(key), list)
                and type(page.get("total_count")) is int for page in pages),
            "Invalid readiness metadata")
    rows = [row for page in pages for row in page[key]]
    require(all(page["total_count"] == len(rows) for page in pages)
            and all(isinstance(row, dict) for row in rows), "Incomplete readiness metadata")
    return rows


def verify_environment(repository):
    environment = api(repository, "environments/release")
    require(isinstance(environment, dict) and environment.get("name") == "release",
            "Release environment is missing")
    problems = []
    if environment.get("can_admins_bypass") is not False:
        problems.append("Disable administrator bypass.")
    rules = environment.get("protection_rules")
    require(isinstance(rules, list) and all(isinstance(rule, dict) for rule in rules),
            "Invalid deployment protection metadata")
    reviewers = [rule for rule in rules if rule.get("type") == "required_reviewers"]
    actual = reviewers[0].get("reviewers") if len(reviewers) == 1 else None
    if (not isinstance(actual, list) or len(actual) != 1 or not isinstance(actual[0], dict)
            or actual[0].get("type") != "Team"
            or not isinstance(actual[0].get("reviewer"), dict)
            or type(actual[0]["reviewer"].get("id")) is not int
            or actual[0]["reviewer"]["id"] != APPROVAL_TEAM):
        problems.append("Require approval from only scylladb/drivers (team ID 8797733).")
    if len(reviewers) != 1 or reviewers[0].get("prevent_self_review") is not False:
        problems.append("Allow deployment self-review.")
    if environment.get("deployment_branch_policy") != {
            "protected_branches": False, "custom_branch_policies": True}:
        problems.append("Use selected deployment branches and tags.")
    policies = items(repository, "environments/release/deployment-branch-policies?per_page=100", "branch_policies")
    if len(policies) != 1 or policies[0].get("name") != "main" or policies[0].get("type") != "branch":
        problems.append("Permit only branch main, with no tag deployment policies.")
    require(not problems, "Release environment is not ready:\n" + "\n".join("- " + problem for problem in problems))


def verify_rollout(repository):
    verify_environment(repository)
    immutable = api(repository, "immutable-releases")
    require(isinstance(immutable, dict) and immutable.get("enabled") is True,
            "Enable repository release immutability")
    rows = items(repository, "environments/release/variables?per_page=100", "variables")
    require(all(isinstance(row.get("name"), str) and isinstance(row.get("value"), str) for row in rows),
            "Invalid release variable metadata")
    variables = {row["name"]: row["value"] for row in rows}
    require(len(variables) == len(rows), "Duplicate release variable metadata")
    missing = VARIABLES - variables.keys()
    require(not missing, "Configure protected release variables: " + ", ".join(sorted(missing)))
    for name in VARIABLES:
        try:
            tag_rules.positive_number(variables[name])
        except tag_rules.ProtectionError:
            raise ReadinessError("Set " + name + " to a positive numeric identifier") from None
    rows = items(repository, "environments/release/secrets?per_page=100", "secrets")
    require(all(isinstance(row.get("name"), str) for row in rows), "Invalid release secret metadata")
    missing = SECRETS - {row["name"] for row in rows}
    require(not missing, "Configure protected release secrets: " + ", ".join(sorted(missing)))
    # Full administrator readback must expose bypass actors. Do not substitute
    # the publisher's deliberately limited metadata-only tag check here.
    try:
        policies = tag_rules.verify(repository, variables["RELEASE_APP_ID"])
    except tag_rules.ProtectionError:
        raise ReadinessError("Configure App-only tag creation and separate immutable v* tags; "
                             "run tag_rules.py check with administrator access") from None
    require(policies == {"creation": int(variables["RELEASE_TAG_CREATION_RULESET_ID"]),
                         "immutable": int(variables["RELEASE_TAG_IMMUTABLE_RULESET_ID"])},
            "Protected ruleset IDs differ from administrator readback")
    main = api(repository, "git/ref/heads/main")
    require(isinstance(main, dict) and isinstance(main.get("object"), dict)
            and main["object"].get("type") == "commit"
            and isinstance(main["object"].get("sha"), str)
            and re.fullmatch(r"[0-9a-f]{40}", main["object"]["sha"]), "Cannot identify current main")
    baseline = main["object"]["sha"]
    runs = items(repository, "actions/workflows/release-dry-run.yml/runs?branch=main"
                 f"&event=workflow_dispatch&status=success&head_sha={baseline}&per_page=100", "workflow_runs")
    require(any(run.get("head_sha") == baseline and run.get("head_branch") == "main"
                and run.get("event") == "workflow_dispatch" and run.get("status") == "completed"
                and run.get("conclusion") == "success" for run in runs),
            "Record a successful Release dry run on current main before closing the release blocker")
    require(api(repository, "git/ref/heads/main") == main, "Main advanced during rollout verification; repeat the checks")


def check(repository, rollout=False):
    try:
        (verify_rollout if rollout else verify_environment)(repository)
    except ReadinessError as error:
        print(str(error), file=sys.stderr)
        return 1
    except Exception:
        print("Cannot verify release readiness; publication is blocked. Check API access and response metadata. "
              "Values withheld.", file=sys.stderr)
        return 2
    print("Release rollout metadata verified; inspect preview artifacts and record the administrator readback."
          if rollout else "Release deployment protections verified.")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("environment", "rollout"))
    parser.add_argument("--repo", required=True)
    args = parser.parse_args()
    return check(args.repo, rollout=args.mode == "rollout")


if __name__ == "__main__":
    sys.exit(main())
