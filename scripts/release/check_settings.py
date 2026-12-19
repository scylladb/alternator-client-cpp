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

"""Read-only administrator audit of release publication configuration."""

import sys

import native_queue


def list_items(endpoint, key=None):
    rows = []
    separator = "&" if "?" in endpoint else "?"
    page = 1
    while True:
        result = native_queue.api(f"{endpoint}{separator}per_page=100&page={page}")
        batch = result[key] if key else result
        rows.extend(batch)
        if len(batch) < 100:
            return rows
        page += 1


def findings():
    problems = []
    rules = list_items("rules/branches/main")
    queue = [row["parameters"] for row in rules if row["type"] == "merge_queue"]
    if queue and (len(queue) != 1 or any(queue[0].get(key) != value for key, value in {
            "max_entries_to_build": 1, "max_entries_to_merge": 1, "min_entries_to_merge": 1,
            "merge_method": "REBASE"}.items()) or queue[0].get("check_response_timeout_minutes", 0) < 120):
        problems.append("Enable main's native merge queue: one build/merge entry, rebase, timeout >= 120 minutes")
    checks = [check for row in rules if row["type"] == "required_status_checks"
              for check in row["parameters"]["required_status_checks"]]
    if queue and not any(row.get("context") == "Release queue validation" and row.get("integration_id") == 15368 for row in checks):
        problems.append("Require GitHub Actions check 'Release queue validation' on main (app ID 15368)")
    if not any(row["type"] == "pull_request"
               and row["parameters"].get("required_approving_review_count", 0) >= 1 for row in rules):
        problems.append("Require at least one pull request approval on main before releasing")
    environment = native_queue.api("environments/release")
    if any(rule["type"] in ("required_reviewers", "wait_timer") for rule in environment["protection_rules"]):
        problems.append("For automatic publication, remove release-environment reviewers/wait timer; PR review gates publication")
    policy = environment["deployment_branch_policy"]
    if not policy or not policy.get("custom_branch_policies"):
        problems.append("Restrict the release environment to main using a custom branch policy")
    else:
        branches = list_items("environments/release/deployment-branch-policies", "branch_policies")
        if {(row["name"], row["type"]) for row in branches} != {("main", "branch")}:
            problems.append("Allow only main in release environment; exclude queue refs and PR branches")
    secrets = list_items("environments/release/secrets", "secrets")
    missing = {"GPG_PRIVATE_KEY", "GPG_PASSPHRASE"} - {row["name"] for row in secrets}
    if missing:
        problems.append("Add release environment secret(s): " + ", ".join(sorted(missing)))
    if native_queue.api("immutable-releases").get("enabled") is not True:
        problems.append("Enable immutable GitHub releases")
    protected = False
    for row in list_items("rulesets?includes_parents=true"):
        if row["target"] != "tag" or row["enforcement"] != "active":
            continue
        rule = native_queue.api(f"rulesets/{row['id']}")
        refs = rule.get("conditions", {}).get("ref_name", {})
        if ({"refs/tags/v*", "~ALL"} & set(refs.get("include", [])) and not refs.get("exclude")
                and not rule.get("bypass_actors") and {r["type"] for r in rule["rules"]} >= {"update", "deletion"}):
            protected = True
    if not protected:
        problems.append("Keep an active v* tag ruleset forbidding updates/deletion with no bypass actors")
    return problems


def main():
    try:
        problems = findings()
        for problem in problems:
            print(problem)
        if not problems:
            print("Release settings passed; signing credentials and token permissions require hosted verification")
        return int(bool(problems))
    except Exception as error:
        print(f"Cannot audit release settings ({type(error).__name__}); configuration remains unverified", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
