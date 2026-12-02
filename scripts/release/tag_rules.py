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

"""Generate and verify separate release-tag creation and immutability rulesets.

Generation and verification are read-only. Installing the generated ruleset is an
explicit administrator operation; the release workflow never changes protections.
"""

import argparse
import json
import re
import subprocess
import sys


class ProtectionError(ValueError):
    pass


def positive_number(value):
    if not isinstance(value, str) or not re.fullmatch(r"[1-9][0-9]*", value):
        raise ProtectionError("Expected a positive numeric identifier")
    return int(value)


def creation_ruleset(app_id):
    return {
        "name": "Release tag creation",
        "target": "tag",
        "enforcement": "active",
        "conditions": {"ref_name": {"include": ["refs/tags/v*"], "exclude": []}},
        "rules": [{"type": "creation"}],
        "bypass_actors": [{"actor_id": positive_number(app_id), "actor_type": "Integration",
                           "bypass_mode": "always"}],
    }


def api(repository, endpoint, *arguments):
    result = subprocess.run(["gh", "api", f"repos/{repository}/{endpoint}", *arguments],
                            capture_output=True, text=True, timeout=60, check=True)
    return json.loads(result.stdout)


def verify(repository, app_id, creation_id=None, immutable_id=None, metadata_only=False):
    expected = creation_ruleset(app_id)
    if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository):
        raise ProtectionError("Expected OWNER/REPOSITORY")
    if metadata_only:
        # The publisher cannot see bypass actors without ruleset-write access.
        # Pin the two policies audited by an administrator instead of granting
        # the publishing credential permission to change the protections.
        ids = [positive_number(creation_id), positive_number(immutable_id)]
        if ids[0] == ids[1]:
            raise ProtectionError("Creation and immutability require separate rulesets")
    else:
        pages = api(repository, "rulesets?includes_parents=true&per_page=100", "--paginate", "--slurp")
        if not isinstance(pages, list) or not pages or any(not isinstance(page, list) for page in pages):
            raise ProtectionError("Invalid paginated ruleset response")
        summaries = [row for page in pages for row in page]
        if any(not isinstance(row, dict) or type(row.get("id")) is not int or row["id"] <= 0
               for row in summaries):
            raise ProtectionError("Invalid ruleset response")
        ids = [row["id"] for row in summaries]
    found = {}
    for identifier in ids:
        rule = api(repository, f"rulesets/{identifier}?includes_parents=true")
        if not isinstance(rule, dict) or type(rule.get("id")) is not int or rule["id"] != identifier:
            raise ProtectionError("Invalid ruleset detail")
        # Require an unconditional rule over every v* tag. Narrow patterns,
        # exclusions and evaluate/disabled policies do not establish protection.
        if (rule.get("target") != "tag" or rule.get("enforcement") != "active"
                or rule.get("conditions") != expected["conditions"]):
            continue
        # Omitted actors are permitted ONLY for explicitly limited runtime
        # metadata checks. Admin setup/readback always requires visible actors.
        visible = "bypass_actors" in rule
        if (rule.get("rules") == expected["rules"]
                and (rule.get("bypass_actors") == expected["bypass_actors"] or (metadata_only and not visible))
                and (not metadata_only or identifier == ids[0])):
            found["creation"] = identifier
        # A creation bypass must never grant the publisher permission to move or
        # delete an existing release tag. Keep the immutable policy separate.
        if (rule.get("rules") in ([{"type": "update"}, {"type": "deletion"}],
                                  [{"type": "deletion"}, {"type": "update"}])
                and (rule.get("bypass_actors") == [] or (metadata_only and not visible))
                and (not metadata_only or identifier == ids[1])):
            found["immutable"] = identifier
    if set(found) != {"creation", "immutable"}:
        raise ProtectionError("Require App-only tag creation and separate immutable v* tags")
    return found


def check(repository, app_id, creation_id=None, immutable_id=None, metadata_only=False):
    try:
        found = verify(repository, app_id, creation_id, immutable_id, metadata_only)
    except Exception:
        print("Cannot verify release-tag protections; publication is blocked. Values withheld.", file=sys.stderr)
        return 2
    if metadata_only:
        print("Pinned tag-rule metadata verified; bypass actors require administrator readback.")
    else:
        print("App-only creation and no-bypass immutability verified: " + json.dumps(found, sort_keys=True))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="operation", required=True)
    generate = modes.add_parser("generate", help="Print creation-only ruleset JSON for administrator review")
    generate.add_argument("--app-id", required=True)
    validate = modes.add_parser("check", help="Verify active remote rulesets without changing them")
    validate.add_argument("--repo", required=True)
    validate.add_argument("--app-id", required=True)
    validate.add_argument("--metadata-only", action="store_true",
                          help="Check pinned policies without claiming to verify hidden bypass actors")
    validate.add_argument("--creation-ruleset-id")
    validate.add_argument("--immutable-ruleset-id")
    args = parser.parse_args()
    if args.operation == "check":
        return check(args.repo, args.app_id, args.creation_ruleset_id, args.immutable_ruleset_id, args.metadata_only)
    try:
        print(json.dumps(creation_ruleset(args.app_id), indent=2))
        return 0
    except ProtectionError as error:
        print(str(error), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
