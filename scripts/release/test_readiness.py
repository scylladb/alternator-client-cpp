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

from contextlib import redirect_stderr, redirect_stdout
from copy import deepcopy
from io import StringIO
import json
import os
import subprocess
import sys
import unittest
from unittest.mock import patch

import readiness


def environment():
    return {"name": "release", "can_admins_bypass": False,
            "deployment_branch_policy": {"protected_branches": False, "custom_branch_policies": True},
            "protection_rules": [{"type": "required_reviewers", "prevent_self_review": False,
                                  "reviewers": [{"type": "Team", "reviewer": {"id": readiness.APPROVAL_TEAM}}]}]}


def page(key, rows):
    return [{"total_count": len(rows), key: rows}]


class ReadinessTests(unittest.TestCase):
    def responses(self):
        baseline = "a" * 40
        return {
            "environments/release": environment(),
            "immutable-releases": {"enabled": True},
            "environments/release/deployment-branch-policies?per_page=100":
                page("branch_policies", [{"name": "main", "type": "branch"}]),
            "environments/release/variables?per_page=100": page("variables", [
                {"name": "RELEASE_APP_ID", "value": "1234"},
                {"name": "RELEASE_TAG_CREATION_RULESET_ID", "value": "11"},
                {"name": "RELEASE_TAG_IMMUTABLE_RULESET_ID", "value": "22"}]),
            "environments/release/secrets?per_page=100": page("secrets", [{"name": name} for name in readiness.SECRETS]),
            "git/ref/heads/main": {"object": {"sha": baseline, "type": "commit"}},
            "actions/workflows/release-dry-run.yml/runs?branch=main&event=workflow_dispatch"
                f"&status=success&head_sha={baseline}&per_page=100": page("workflow_runs", [
                    {"head_sha": baseline, "head_branch": "main", "event": "workflow_dispatch",
                     "status": "completed", "conclusion": "success"}]),
        }

    def check(self, responses, rollout=False, policies=None):
        def api(repository, endpoint, *arguments):
            self.assertEqual(repository, "owner/repo")
            self.assertEqual(arguments, ("--paginate", "--slurp") if "?" in endpoint else ())
            return responses[endpoint]
        stderr = StringIO()
        with patch.object(readiness, "api", side_effect=api), \
                patch.object(readiness.tag_rules, "verify", return_value=policies or {"creation": 11, "immutable": 22}) as rules, \
                redirect_stderr(stderr), redirect_stdout(StringIO()):
            result = readiness.check("owner/repo", rollout=rollout)
        return result, stderr.getvalue(), rules

    def test_environment_check_needs_only_deployment_metadata(self):
        responses = self.responses()
        responses = {name: row for name, row in responses.items()
                     if name == "environments/release" or "deployment-branch-policies" in name}
        result, error, rules = self.check(responses)
        self.assertEqual(result, 0, error)
        rules.assert_not_called()

    def test_unsafe_or_incomplete_environment_fails_closed(self):
        valid = environment()
        invalid = [None, {}, {**valid, "name": "other"}, {**valid, "can_admins_bypass": True},
                   {**valid, "can_admins_bypass": None}, {**valid, "deployment_branch_policy": None},
                   {**valid, "protection_rules": []}, {**valid, "protection_rules": [None]}]
        for field, value in (("reviewers", []), ("reviewers", [{"type": "User", "reviewer": {"id": readiness.APPROVAL_TEAM}}]),
                             ("reviewers", [{"type": "Team", "reviewer": {"id": 1}}]),
                             ("reviewers", [{"type": "Team", "reviewer": None}]),
                             ("prevent_self_review", True), ("prevent_self_review", None)):
            changed = deepcopy(valid)
            changed["protection_rules"][0][field] = value
            invalid.append(changed)
        changed = deepcopy(valid)
        changed["protection_rules"] *= 2
        invalid.append(changed)
        for value in invalid:
            with self.subTest(environment=value):
                responses = self.responses()
                responses["environments/release"] = value
                self.assertNotEqual(self.check(responses)[0], 0)

    def test_branch_and_tag_allowances_are_checked_across_every_page(self):
        endpoint = "environments/release/deployment-branch-policies?per_page=100"
        invalid = [[], [{}], [{"total_count": True, "branch_policies": []}],
                   [{"total_count": 2, "branch_policies": [{"name": "main", "type": "branch"}]}],
                   page("branch_policies", [{"name": "*", "type": "branch"}]),
                   page("branch_policies", [{"name": "main", "type": "tag"}]),
                   [{"total_count": 2, "branch_policies": [{"name": "main", "type": "branch"}]},
                    {"total_count": 2, "branch_policies": [{"name": "v*", "type": "tag"}]}]]
        for value in invalid:
            with self.subTest(pages=value):
                responses = self.responses()
                responses[endpoint] = value
                self.assertNotEqual(self.check(responses)[0], 0)

    def test_rollout_verifies_protected_settings_full_tag_policies_and_rehearsal(self):
        result, error, rules = self.check(self.responses(), rollout=True)
        self.assertEqual(result, 0, error)
        rules.assert_called_once_with("owner/repo", "1234")
        # In particular, no metadata-only relaxation is passed to the admin check.

    def test_rollout_rejects_missing_or_malformed_app_settings(self):
        endpoint = "environments/release/variables?per_page=100"
        original = self.responses()[endpoint][0]["variables"]
        for rows in ([], original[:-1], original + original[:1],
                     [{**row, "value": "0"} for row in original],
                     [{**row, "value": "credential-bearing-value"} for row in original]):
            responses = self.responses()
            responses[endpoint] = page("variables", rows)
            result, error, _ = self.check(responses, rollout=True)
            self.assertNotEqual(result, 0)
            self.assertNotIn("credential-bearing-value", error)
        responses = self.responses()
        responses["environments/release/secrets?per_page=100"] = page("secrets", [{"name": "GPG_PRIVATE_KEY"}])
        self.assertNotEqual(self.check(responses, rollout=True)[0], 0)
        self.assertNotEqual(self.check(self.responses(), rollout=True, policies={"creation": 33, "immutable": 22})[0], 0)

    def test_rollout_requires_release_immutability(self):
        for value in (None, {}, {"enabled": False}, {"enabled": 1}):
            responses = self.responses()
            responses["immutable-releases"] = value
            self.assertNotEqual(self.check(responses, rollout=True)[0], 0)

    def test_rollout_requires_successful_dispatch_for_current_main(self):
        original = self.responses()
        endpoint = next(name for name in original if name.startswith("actions/workflows/"))
        run = original[endpoint][0]["workflow_runs"][0]
        for field, value in (("head_sha", "b" * 40), ("head_branch", "other"), ("event", "push"),
                             ("status", "in_progress"), ("conclusion", "failure")):
            responses = deepcopy(original)
            responses[endpoint] = page("workflow_runs", [{**run, field: value}])
            self.assertNotEqual(self.check(responses, rollout=True)[0], 0)
        responses = deepcopy(original)
        responses[endpoint] = page("workflow_runs", [])
        self.assertNotEqual(self.check(responses, rollout=True)[0], 0)
        responses = deepcopy(original)
        responses["git/ref/heads/main"] = {"object": {"sha": "invalid", "type": "commit"}}
        self.assertNotEqual(self.check(responses, rollout=True)[0], 0)

    def test_main_advancing_during_rollout_invalidates_rehearsal_evidence(self):
        responses = self.responses()
        calls = 0
        def api(repository, endpoint, *arguments):
            nonlocal calls
            if endpoint == "git/ref/heads/main":
                calls += 1
                return {"object": {"sha": ("a" if calls == 1 else "b") * 40, "type": "commit"}}
            return responses[endpoint]
        with patch.object(readiness, "api", side_effect=api), \
                patch.object(readiness.tag_rules, "verify", return_value={"creation": 11, "immutable": 22}), \
                self.assertRaisesRegex(readiness.ReadinessError, "Main advanced"):
            readiness.verify_rollout("owner/repo")

    def test_read_only_token_is_scoped_to_policy_reads(self):
        with patch.dict(os.environ, {"GH_TOKEN": "publishing-token", "RELEASE_READINESS_TOKEN": "read-token"}), \
                patch.object(readiness.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "{}")) as run:
            readiness.api("owner/repo", "environments/release")
            self.assertEqual(run.call_args.kwargs["env"]["GH_TOKEN"], "read-token")
            self.assertEqual(os.environ["GH_TOKEN"], "publishing-token")
            self.assertEqual(run.call_args.args[0], ["gh", "api", "repos/owner/repo/environments/release"])
        with patch.dict(os.environ, {"RELEASE_READINESS_TOKEN": ""}), \
                patch.object(readiness.subprocess, "run") as run, self.assertRaises(readiness.ReadinessError):
            readiness.api("owner/repo", "environments/release")
        run.assert_not_called()

    def test_cli_fails_closed_without_echoing_api_failures_or_response_values(self):
        for failure in (subprocess.CalledProcessError(1, ["gh"], stderr="credential-bearing-value"),
                        subprocess.TimeoutExpired(["credential-bearing-value"], 60),
                        json.JSONDecodeError("credential-bearing-value", "invalid", 0)):
            stderr = StringIO()
            with patch.object(readiness, "api", side_effect=failure), \
                    patch.object(sys, "argv", ["readiness.py", "environment", "--repo", "owner/repo"]), \
                    redirect_stderr(stderr):
                self.assertEqual(readiness.main(), 2)
            self.assertIn("publication is blocked", stderr.getvalue())
            self.assertNotIn("credential-bearing-value", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
