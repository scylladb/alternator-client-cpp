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

from contextlib import redirect_stderr
from copy import deepcopy
from io import StringIO
import subprocess
import unittest
from unittest.mock import patch

import tag_rules


class TagRuleTests(unittest.TestCase):
    def policies(self):
        creation = {"id": 11, **tag_rules.creation_ruleset("1234")}
        immutable = {**creation, "id": 22, "rules": [{"type": "update"}, {"type": "deletion"}],
                     "bypass_actors": []}
        return creation, immutable

    def verify(self, policies, metadata_only=False, pages=None, **kwargs):
        details = {rule["id"]: rule for rule in policies}
        if pages is None:
            pages = [[{"id": number}] for number in details]
        def response(repository, endpoint, *args):
            self.assertEqual(repository, "owner/repo")
            if endpoint.startswith("rulesets?"):
                self.assertEqual(args, ("--paginate", "--slurp"))
                self.assertIn("includes_parents=true", endpoint)
                return pages
            self.assertIn("?includes_parents=true", endpoint)
            return details[int(endpoint.split("/")[1].split("?")[0])]
        with patch.object(tag_rules, "api", side_effect=response):
            return tag_rules.verify("owner/repo", "1234", metadata_only=metadata_only, **kwargs)

    def test_generated_rule_grants_only_the_app_creation_bypass(self):
        rule = tag_rules.creation_ruleset("1234")
        self.assertEqual(rule["rules"], [{"type": "creation"}])
        self.assertEqual(rule["bypass_actors"], [{"actor_id": 1234, "actor_type": "Integration", "bypass_mode": "always"}])
        self.assertEqual(rule["conditions"], {"ref_name": {"include": ["refs/tags/v*"], "exclude": []}})
        self.assertEqual(rule["enforcement"], "active")
        for identifier in ("", "0", "-1", "1;exit", "1\n", "01", None):
            with self.subTest(identifier=identifier), self.assertRaises(tag_rules.ProtectionError):
                tag_rules.creation_ruleset(identifier)

    def test_admin_readback_checks_both_policies_across_pages(self):
        self.assertEqual(self.verify(self.policies()), {"creation": 11, "immutable": 22})
        creation, immutable = self.policies()
        immutable["rules"].reverse()
        self.assertEqual(self.verify([creation, immutable]), {"creation": 11, "immutable": 22})

    def test_admin_readback_rejects_missing_wrong_or_broader_bypasses(self):
        for actors in (None, [], [{"actor_id": 1234, "actor_type": "Integration", "bypass_mode": "exempt"}],
                       [{"actor_id": 5678, "actor_type": "Integration", "bypass_mode": "always"}],
                       [{"actor_id": 1, "actor_type": "OrganizationAdmin", "bypass_mode": "always"}]):
            creation, immutable = self.policies()
            if actors is None:
                del creation["bypass_actors"]
            else:
                creation["bypass_actors"] = actors
            with self.subTest(actors=actors), self.assertRaises(tag_rules.ProtectionError):
                self.verify([creation, immutable])
        creation, immutable = self.policies()
        creation["bypass_actors"].append({"actor_id": 5, "actor_type": "Team", "bypass_mode": "always"})
        with self.assertRaises(tag_rules.ProtectionError):
            self.verify([creation, immutable])

    def test_no_publisher_bypass_on_immutable_policy(self):
        creation, immutable = self.policies()
        immutable["bypass_actors"] = deepcopy(creation["bypass_actors"])
        with self.assertRaises(tag_rules.ProtectionError):
            self.verify([creation, immutable])
        creation["rules"].extend(immutable["rules"])
        with self.assertRaises(tag_rules.ProtectionError):
            self.verify([creation, immutable])

    def test_disabled_narrow_or_excluded_policies_do_not_establish_protection(self):
        alterations = [
            ("enforcement", "disabled"), ("enforcement", "evaluate"), ("target", "branch"),
            ("conditions", {"ref_name": {"include": ["refs/tags/v1.*"], "exclude": []}}),
            ("conditions", {"ref_name": {"include": ["refs/tags/v*"], "exclude": ["refs/tags/v0.*"]}}),
            ("rules", [{"type": "deletion"}]),
        ]
        for selected in (0, 1):
            for key, value in alterations:
                policies = self.policies()
                policies[selected][key] = value
                with self.subTest(selected=selected, key=key, value=value), self.assertRaises(tag_rules.ProtectionError):
                    self.verify(policies)

    def test_missing_and_invalid_responses_fail_closed(self):
        for pages in (None, [], {}, [None], [[{}]], [[{"id": True}]], [[{"id": 0}]]):
            with self.subTest(pages=pages), patch.object(tag_rules, "api", return_value=pages), \
                    self.assertRaises(tag_rules.ProtectionError):
                tag_rules.verify("owner/repo", "1234")
        for policies in ([], [self.policies()[0]], [self.policies()[1]]):
            with self.subTest(policies=policies), self.assertRaises(tag_rules.ProtectionError):
                self.verify(policies)

    def test_runtime_checks_pinned_policies_without_claiming_hidden_bypass_verification(self):
        policies = self.policies()
        for policy in policies:
            del policy["bypass_actors"]
        self.assertEqual(self.verify(policies, True, creation_id="11", immutable_id="22"),
                         {"creation": 11, "immutable": 22})
        for creation_id, immutable_id in (("", "22"), ("11", ""), ("11", "11"), ("22", "11")):
            with self.subTest(creation_id=creation_id, immutable_id=immutable_id), self.assertRaises(tag_rules.ProtectionError):
                self.verify(policies, True, creation_id=creation_id, immutable_id=immutable_id)

    def test_runtime_rejects_visible_wrong_bypasses(self):
        for policy in (0, 1):
            policies = self.policies()
            policies[policy]["bypass_actors"] = [{"actor_id": 5, "actor_type": "Team", "bypass_mode": "always"}]
            with self.subTest(policy=policy), self.assertRaises(tag_rules.ProtectionError):
                self.verify(policies, True, creation_id="11", immutable_id="22")

    def test_api_reads_only_and_withholds_error_payloads(self):
        with patch.object(tag_rules.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, '{}')) as run:
            self.assertEqual(tag_rules.api("owner/repo", "rulesets"), {})
            self.assertEqual(run.call_args.args[0], ["gh", "api", "repos/owner/repo/rulesets"])
            self.assertTrue(run.call_args.kwargs["capture_output"])
            self.assertTrue(run.call_args.kwargs["check"])
        for error in (subprocess.CalledProcessError(1, ["secret"], stderr="secret"),
                      subprocess.TimeoutExpired("secret", 60), ValueError("secret")):
            stderr = StringIO()
            with patch.object(tag_rules, "api", side_effect=error), redirect_stderr(stderr):
                self.assertEqual(tag_rules.check("owner/repo", "1234"), 2)
            self.assertIn("publication is blocked", stderr.getvalue())
            self.assertNotIn("secret", stderr.getvalue())
        with patch.object(tag_rules, "api") as api, redirect_stderr(StringIO()):
            self.assertEqual(tag_rules.check("invalid;repository", "1234"), 2)
            api.assert_not_called()


if __name__ == "__main__":
    unittest.main()
