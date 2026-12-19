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

import json
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import patch

import check_settings
import lifecycle
import merged_pr
import native_queue as metadata
import publication
import signing
import test_lifecycle
import test_signing


@unittest.skipUnless(shutil.which("gpg") and shutil.which("git"), "Git and GnuPG required")
class ReleaseTests(unittest.TestCase):
    setUpClass = classmethod(test_signing.SigningTests.setUpClass.__func__)
    tearDownClass = classmethod(test_signing.SigningTests.tearDownClass.__func__)
    repository = test_signing.SigningTests.repository
    source = test_lifecycle.LifecycleTests.source
    remote = test_lifecycle.LifecycleTests.remote

    def commit(self, tree, parent, message):
        return metadata.git("-c", "user.name=Test", "-c", "user.email=test@example.invalid", "commit-tree",
                            tree, "-p", parent, "-m", message)

    def fixture_source(self, directory):
        plan = self.source()
        self.remote(directory, plan["baseline"])
        head = self.commit(plan["tree"], plan["baseline"], "Version PR")
        landed = self.commit(plan["tree"], plan["baseline"], "Rebased version PR")
        metadata.git("push", "origin", head + ":refs/pull/7/head", head + ":refs/pull/7/merge",
                     landed + ":refs/heads/main")
        source = {"merged": True, "state": "closed", "commits": 1, "merge_commit_sha": landed,
                  "base": {"ref": "main", "sha": plan["baseline"]},
                  "head": {"sha": head, "ref": "release/0.1.0", "repo": {"full_name": metadata.REPOSITORY}}}
        return plan, source, landed

    def test_version_only_pr_and_optional_queue_validate_exact_tree(self):
        with self.repository() as directory:
            plan, source, landed = self.fixture_source(directory)
            os.environ["GITHUB_SHA"] = source["head"]["sha"]
            with patch.object(metadata, "event", return_value={"number": 7, "pull_request": source}), \
                    patch.object(metadata, "repository", return_value=metadata.REPOSITORY), \
                    patch.object(metadata, "output") as output:
                metadata.pr()
                output.assert_called_once_with(version="0.1.0", target=source["head"]["sha"])
                source["commits"] = 2
                with self.assertRaises(lifecycle.ReleaseError):
                    metadata.pr()
                source["commits"] = 1
                metadata.git("push", "origin", "+" + landed + ":refs/pull/7/merge")
                # Same tree with a different merge SHA remains valid.
                metadata.pr()
                changed = self.commit(lifecycle.version_tree(landed, "0.2.0"), landed, "Changed merge tree")
                metadata.git("push", "origin", changed + ":refs/pull/7/merge")
                with self.assertRaisesRegex(lifecycle.ReleaseError, "merge tree differs"):
                    metadata.pr()
            group = {"base_sha": plan["baseline"], "head_sha": source["head"]["sha"],
                     "base_ref": "refs/heads/main", "head_ref": "refs/heads/gh-readonly-queue/main/pr-7-aabb"}
            metadata.git("checkout", "--detach", source["head"]["sha"])
            check = {"name": "Release PR validation", "conclusion": "success",
                     "head_sha": source["head"]["sha"], "app": {"slug": "github-actions"}}
            checks = {"total_count": 1, "check_runs": [check]}

            def queue_api(endpoint):
                if endpoint == "pulls/7":
                    return {**source, "state": "open"}
                self.assertEqual(endpoint, f"commits/{source['head']['sha']}/check-runs?per_page=100&filter=latest")
                return checks

            with patch.object(metadata, "event", return_value={"merge_group": group}), \
                    patch.object(metadata, "repository", return_value=metadata.REPOSITORY), \
                    patch.object(metadata, "api", side_effect=queue_api), \
                    patch.object(metadata, "output") as output:
                metadata.queue()
                output.assert_called_once_with(release=True, version="0.1.0", target=source["head"]["sha"])
                rejected = [{"total_count": 0, "check_runs": []},
                            {"total_count": 101, "check_runs": [check]}]
                for change in ({"conclusion": "failure"}, {"conclusion": "cancelled"},
                               {"conclusion": None}, {"head_sha": "a" * 40},
                               {"app": {"slug": "other-app"}}, {"name": "other-check"}):
                    rejected.append({"total_count": 1, "check_runs": [{**check, **change}]})
                for response in rejected:
                    with self.subTest(checks=response):
                        checks = response
                        output.reset_mock()
                        with self.assertRaises(lifecycle.ReleaseError):
                            metadata.queue()
                        output.assert_not_called()
                with patch.object(metadata, "api", side_effect=[{**source, "state": "open"},
                                      lifecycle.ReleaseError("Simulated API outage")]), \
                        self.assertRaises(lifecycle.ReleaseError):
                    metadata.queue()

    def test_development_snapshot_queue_entry_runs_ordinary_ci(self):
        with self.repository() as directory:
            _, _, landed = self.fixture_source(directory)
            snapshot = self.commit(lifecycle.version_tree(landed, "0.1.1-SNAPSHOT"), landed, "Development version")
            metadata.git("checkout", "--detach", snapshot)
            group = {"base_sha": landed, "head_sha": snapshot, "base_ref": "refs/heads/main"}
            with patch.dict(os.environ, {"GITHUB_SHA": snapshot}), \
                    patch.object(metadata, "event", return_value={"merge_group": group}), \
                    patch.object(metadata, "output") as output, patch.object(metadata, "api") as api:
                metadata.queue()
                output.assert_called_once_with(release=False, target=snapshot)
                api.assert_not_called()

    def test_merged_handoff_pins_validation_and_excludes_later_main_changes(self):
        with self.repository() as directory:
            plan, source, landed = self.fixture_source(directory)
            later = self.commit(lifecycle.version_tree(landed, "0.2.0-SNAPSHOT"), landed, "Later main")
            metadata.git("push", "origin", later + ":refs/heads/main")
            with patch.object(merged_pr, "api", side_effect=lambda endpoint: source if endpoint == "pulls/7" else self.fail(endpoint)), \
                    patch.object(merged_pr, "repository", return_value=metadata.REPOSITORY), \
                    patch.object(merged_pr, "validation_run", return_value={"id": 42, "run_attempt": 2}):
                info = merged_pr.inspect(7)
                self.assertEqual(info["landed"], landed)
                self.assertEqual(info["tree"], plan["tree"])
                self.assertEqual(info["producer_attempt"], 2)
                source["merge_commit_sha"] = later
                with self.assertRaises(lifecycle.ReleaseError):
                    merged_pr.inspect(7)

    def test_metadata_rejects_unrelated_changes_and_invalid_versions(self):
        with self.repository() as directory:
            plan, source, _ = self.fixture_source(directory)
            Path("extra.txt").write_text("unreviewed release code")
            metadata.git("add", "extra.txt")
            changed = self.commit(metadata.git("write-tree"), plan["baseline"], "Extra source")
            with self.assertRaises(lifecycle.ReleaseError):
                metadata.validate_diff(plan["baseline"], changed)
            head = source["head"]["sha"]
            self.assertEqual(metadata.validate_diff(plan["baseline"], head), "0.1.0")
            self.assertEqual(metadata.source_version(plan["baseline"]), "0.1.0-SNAPSHOT")

    def signed_tag(self, source, value):
        with signing.signing_session() as env:
            target = publication.create_commit(source, value, env)
            lifecycle.git("tag", "-s", "-m", "v" + value, "v" + value, target, env=env)
        return target

    def test_signed_replacement_preserves_tree_and_parent_and_excludes_metadata(self):
        with self.repository() as directory:
            plan, source, landed = self.fixture_source(directory)
            target = self.signed_tag(landed, "0.1.0")
            self.assertEqual(metadata.git("show", "-s", "--format=%P", target), plan["baseline"])
            self.assertEqual(metadata.git("rev-parse", target + "^{tree}"), plan["tree"])
            self.assertNotIn(landed, metadata.git("rev-list", target).splitlines())
            self.assertEqual(lifecycle.remote_refs()["refs/heads/main"], landed)
            signing.verify_tag("v0.1.0", target)
            with self.assertRaises(lifecycle.ReleaseError):
                publication.verify_release_commit(landed, target, "0.2.0")
            with self.assertRaises((lifecycle.ReleaseError, signing.SigningError)):
                publication.verify_release_commit(landed, source["head"]["sha"], "0.1.0")

    def test_remote_tag_recovers_same_signed_commit_without_signing(self):
        with self.repository() as directory:
            plan, source, landed = self.fixture_source(directory)
            target = self.signed_tag(landed, "0.1.0")
            metadata.git("push", "origin", "refs/tags/v0.1.0:refs/tags/v0.1.0")
            tag_object = metadata.git("rev-parse", "refs/tags/v0.1.0")
            response = {"tag": "v0.1.0", "verification": {"verified": True},
                        "object": {"type": "commit", "sha": target}}
            with patch.object(publication, "api", return_value=response), \
                    patch.object(signing, "signing_session") as session:
                self.assertEqual(publication.existing_target(landed, "0.1.0", publication.remote_tags()), target)
                session.assert_not_called()
                response["verification"]["verified"] = False
                with self.assertRaises(lifecycle.ReleaseError):
                    publication.existing_target(landed, "0.1.0", publication.remote_tags())

    def test_candidate_preflight_accepts_verified_rebased_landing_only_for_identical_tree(self):
        with self.repository() as directory:
            plan, source, landed = self.fixture_source(directory)
            target = self.signed_tag(landed, "0.1.0")
            metadata.git("push", "origin", "refs/tags/v0.1.0:refs/tags/v0.1.0")
            response = {"tag": "v0.1.0", "verification": {"verified": True},
                        "object": {"type": "commit", "sha": target}}
            with patch.object(publication, "api", return_value=response):
                tags = publication.remote_tags()
                self.assertEqual(publication.existing_target(source["head"]["sha"], "0.1.0", tags, candidate=True), target)
                with self.assertRaises(lifecycle.ReleaseError):
                    publication.existing_target(source["head"]["sha"], "0.1.0", tags)
                changed = self.commit(lifecycle.version_tree(landed, "0.2.0"), landed, "Different candidate tree")
                with self.assertRaisesRegex(lifecycle.ReleaseError, "Candidate tree differs"):
                    publication.existing_target(changed, "0.1.0", tags, candidate=True)
                metadata.git("push", "origin", "+" + plan["baseline"] + ":refs/heads/main")
                with self.assertRaisesRegex(lifecycle.ReleaseError, "Signed source must land"):
                    publication.existing_target(source["head"]["sha"], "0.1.0", tags, candidate=True)

    def test_invalid_note_boundary_stops_before_signing_and_pushing(self):
        with self.repository() as directory:
            plan, _, landed = self.fixture_source(directory)
            unrelated = self.commit(plan["tree"], plan["baseline"], "Unrelated history")
            metadata.git("tag", "--no-sign", "v0.0.9", unrelated)
            metadata.git("push", "origin", "refs/tags/v0.0.9:refs/tags/v0.0.9")
            before = lifecycle.remote_refs()
            with patch.object(metadata, "REPOSITORY", "owner/repo"), \
                    patch.object(publication, "blockers"), patch.object(lifecycle, "releases", return_value=[]), \
                    patch.object(signing, "signing_session") as session:
                with self.assertRaisesRegex(lifecycle.ReleaseError, "No preceding release tag"):
                    publication.publish(landed, "0.1.0")
                session.assert_not_called()
            self.assertEqual(lifecycle.remote_refs(), before)

    def test_failed_release_creation_recovers_real_pushed_tag_after_main_advances(self):
        with self.repository() as directory:
            plan, _, landed = self.fixture_source(directory)
            published = []
            real_git, real_command = metadata.git, lifecycle.command

            def local_git(*args):
                return real_git(*(arg.replace("https://github.com/owner/repo.git", "origin") for arg in args))

            def api(endpoint, *args):
                if endpoint.startswith("git/tags/"):
                    return {"tag": "v0.1.0", "verification": {"verified": True},
                            "object": {"type": "commit", "sha": real_git("rev-parse", "v0.1.0^{commit}")}}
                if endpoint.startswith("commits/"):
                    identity = {"name": publication.PUBLISHER_NAME, "email": publication.PUBLISHER_EMAIL}
                    return {"sha": endpoint.split("/")[1], "commit": {"verification": {"verified": True},
                            "author": identity, "committer": identity}}
                if endpoint == "releases/latest":
                    return published[0]
                raise AssertionError(endpoint)

            def command(args, **kwargs):
                if args[:3] == ["gh", "release", "create"]:
                    if not published:
                        raise lifecycle.ReleaseError("Simulated failed release creation")
                    return b""
                return real_command(args, **kwargs)

            with patch.object(metadata, "REPOSITORY", "owner/repo"), \
                    patch.object(publication, "git", side_effect=local_git), \
                    patch.object(publication, "api", side_effect=api), patch.object(publication, "blockers"), \
                    patch.object(lifecycle, "releases", side_effect=lambda repo: list(published)), \
                    patch.object(lifecycle, "command", side_effect=command):
                with self.assertRaisesRegex(lifecycle.ReleaseError, "Simulated"):
                    publication.publish(landed, "0.1.0")
                original_tag = publication.remote_tags()["v0.1.0"]
                target = real_git("rev-parse", "v0.1.0^{commit}")
                publication.verify_release_commit(landed, target, "0.1.0")
                later = self.commit(lifecycle.version_tree(landed, "0.2.0-SNAPSHOT"), landed, "Later main")
                real_git("push", "origin", later + ":refs/heads/main")

                def finish(args, **kwargs):
                    if args[:3] == ["gh", "release", "create"]:
                        published.append({"id": 1, "tag_name": "v0.1.0", "name": "v0.1.0",
                                          "draft": False, "prerelease": False, "immutable": True})
                        return b""
                    return real_command(args, **kwargs)

                with patch.object(signing, "signing_session") as session, \
                        patch.object(lifecycle, "command", side_effect=finish):
                    publication.publish(landed, "0.1.0")
                    publication.publish(landed, "0.1.0")
                    session.assert_not_called()
                self.assertEqual(len(published), 1)
                self.assertEqual(publication.remote_tags()["v0.1.0"], original_tag)
                self.assertEqual(lifecycle.remote_refs()["refs/heads/main"], later)
                self.assertEqual(real_git("rev-parse", target + "^{tree}"), plan["tree"])

    def test_note_boundary_uses_validated_source_for_replacement_and_legacy_child(self):
        with self.repository() as directory:
            _, _, landed = self.fixture_source(directory)
            self.signed_tag(landed, "0.1.0")
            metadata.git("push", "origin", "refs/tags/v0.1.0:refs/tags/v0.1.0")
            next_source = self.commit(lifecycle.version_tree(landed, "0.2.0"), landed, "Next release")
            metadata.git("push", "origin", next_source + ":refs/heads/main")
            self.assertEqual(publication.previous_tag(next_source, "0.2.0", publication.remote_tags()), "v0.1.0")
            with signing.signing_session() as env:
                target = lifecycle.git("commit-tree", "-S", metadata.git("rev-parse", landed + "^{tree}"),
                                       "-p", landed, "-m", publication.message(landed, "0.1.0"), env=env).decode().strip()
            publication.verify_release_commit(landed, target, "0.1.0")
            # A legacy child uses the same source trailer and must also be selectable.
            metadata.git("tag", "--no-sign", "-d", "v0.1.0")
            with signing.signing_session() as env:
                lifecycle.git("tag", "-s", "-m", "v0.1.0", "v0.1.0", target, env=env)
            # Select through an isolated local remote, leaving existing published tags untouched.
            legacy_remote = directory / "legacy.git"
            metadata.git("init", "--bare", str(legacy_remote))
            metadata.git("remote", "set-url", "origin", str(legacy_remote))
            metadata.git("push", "origin", "refs/tags/v0.1.0:refs/tags/v0.1.0")
            self.assertEqual(publication.previous_tag(next_source, "0.2.0", publication.remote_tags()), "v0.1.0")

    def test_note_boundary_accepts_ordinary_ancestral_tags_and_skips_invalid_side_tags(self):
        with self.repository() as directory:
            plan, _, landed = self.fixture_source(directory)
            metadata.git("tag", "--no-sign", "v0.0.1", plan["baseline"])
            metadata.git("-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                         "tag", "--no-sign", "-a", "v0.0.2", plan["baseline"], "-m", "Historical release")
            # These higher tags are outside source history and cannot be trusted boundaries.
            no_trailer = self.commit(plan["tree"], plan["baseline"], "Unrelated commit")
            invalid = self.commit(plan["tree"], plan["baseline"], publication.message(plan["baseline"], "0.0.3"))
            metadata.git("tag", "--no-sign", "v0.0.3", invalid)
            metadata.git("tag", "--no-sign", "v0.0.4", no_trailer)
            for tag in ("v0.0.1", "v0.0.2", "v0.0.3", "v0.0.4"):
                metadata.git("push", "origin", f"refs/tags/{tag}:refs/tags/{tag}")
            self.assertEqual(publication.previous_tag(landed, "0.1.0", publication.remote_tags()), "v0.0.2")
            with self.assertRaisesRegex(lifecycle.ReleaseError, "No preceding release tag"):
                publication.previous_tag(landed, "0.1.0", {"v0.0.3": "unused", "v0.0.4": "unused"})
            self.assertIsNone(publication.previous_tag(landed, "0.1.0", {}))

    def test_note_boundary_finds_ordinary_tag_on_merged_side_history(self):
        with self.repository() as directory:
            plan, _, landed = self.fixture_source(directory)
            side = self.commit(plan["tree"], plan["baseline"], "Historical side branch release")
            metadata.git("tag", "--no-sign", "v0.0.1", side)
            metadata.git("push", "origin", "refs/tags/v0.0.1:refs/tags/v0.0.1")
            merged = metadata.git("-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                                  "commit-tree", plan["tree"], "-p", landed, "-p", side, "-m", "Merge side history")
            source = self.commit(lifecycle.version_tree(merged, "0.2.0"), merged, "Release metadata")
            self.assertEqual(publication.previous_tag(source, "0.2.0", publication.remote_tags()), "v0.0.1")


class ValidationTests(unittest.TestCase):
    def workflow(self):
        repo = {"full_name": metadata.REPOSITORY}
        return {"id": 42, "run_attempt": 2, "path": merged_pr.WORKFLOW, "event": "pull_request",
                "status": "completed", "conclusion": "success", "head_sha": "a" * 40,
                "head_branch": "release/1.2.3", "repository": repo, "head_repository": repo}

    def test_validation_rejects_wrong_workflow_source_attempt_and_gate(self):
        workflow = self.workflow()
        source = {"head": {"sha": "a" * 40, "ref": "release/1.2.3"}}
        jobs = {"total_count": 1, "jobs": [{"name": "Release PR validation", "conclusion": "success", "head_sha": "a" * 40}]}
        changes = [{"event": "workflow_dispatch"}, {"path": ".github/workflows/tests.yml"},
                   {"conclusion": "failure"}, {"head_sha": "b" * 40}, {"head_branch": "release/other"},
                   {"head_repository": {"full_name": "fork/repo"}}]
        with patch.object(merged_pr, "repository", return_value=metadata.REPOSITORY):
            for change in changes:
                with self.subTest(change=change), patch.object(merged_pr, "api", return_value={**workflow, **change}), \
                        self.assertRaises(lifecycle.ReleaseError):
                    merged_pr.validation_run(source, 42)
            with patch.object(merged_pr, "api", side_effect=[workflow, jobs]) as api:
                self.assertEqual(merged_pr.validation_run(source, 42), workflow)
                self.assertEqual(api.call_args_list[0].args, ("actions/runs/42",))
                self.assertEqual(api.call_args_list[1].args, ("actions/runs/42/attempts/2/jobs?per_page=100",))
            for change in ({"conclusion": "failure"}, {"head_sha": "b" * 40}):
                bad = {**jobs, "jobs": [{**jobs["jobs"][0], **change}]}
                with patch.object(merged_pr, "api", side_effect=[workflow, bad]), self.assertRaises(lifecycle.ReleaseError):
                    merged_pr.validation_run(source, 42)

    def test_validation_accepts_ref_suffixed_workflow_paths(self):
        source = {"head": {"sha": "a" * 40, "ref": "release/1.2.3"}}
        workflow = {**self.workflow(), "path": merged_pr.WORKFLOW + "@refs/pull/7/merge"}
        jobs = {"total_count": 1, "jobs": [{"name": "Release PR validation", "conclusion": "success", "head_sha": "a" * 40}]}
        inventory = {"total_count": 1, "workflow_runs": [workflow]}
        with patch.object(merged_pr, "repository", return_value=metadata.REPOSITORY), \
                patch.object(merged_pr, "api", side_effect=[inventory, workflow, jobs]):
            self.assertEqual(merged_pr.validation_run(source), workflow)

    def test_verified_partial_tag_can_complete_after_a_newer_release_without_taking_latest(self):
        with patch.object(publication, "repository", return_value=metadata.REPOSITORY), \
                patch.object(publication, "source_version", return_value="1.2.0"), \
                patch.object(publication, "blockers"), \
                patch.object(publication, "remote_tags", return_value={"v1.2.0": "a" * 40, "v1.3.0": "b" * 40}), \
                patch.object(publication, "existing_target", return_value="c" * 40) as existing, \
                patch.object(publication, "release_state", return_value=None), \
                patch.object(publication, "previous_tag", return_value=None):
            self.assertEqual(publication.preflight("d" * 40, "1.2.0")[0], "c" * 40)
            existing.return_value = None
            with self.assertRaisesRegex(lifecycle.ReleaseError, "exceed stable tags"):
                publication.preflight("d" * 40, "1.2.0")
        with patch.object(publication, "preflight", return_value=("c" * 40, None, {})), \
                patch.object(publication, "repository", return_value=metadata.REPOSITORY), \
                patch.object(publication, "verify_published_commit"), patch.object(publication, "previous_tag", return_value=None), \
                patch.object(publication, "latest_release", return_value={"id": 2, "tag_name": "v1.3.0"}), \
                patch.object(publication, "blockers"), patch.object(lifecycle, "command") as command, \
                patch.object(publication, "wait_published") as wait:
            publication.publish("d" * 40, "1.2.0")
            self.assertIn("--latest=false", command.call_args.args[0])
            wait.assert_called_once_with("d" * 40, "1.2.0", "c" * 40, expected_latest=2)
        with patch.object(publication, "remote_tags", return_value={}), \
                patch.object(publication, "existing_target", return_value="c" * 40), \
                patch.object(publication, "release_state", return_value={"id": 1}), \
                patch.object(publication, "api", return_value={"id": 2}), patch.object(publication.time, "sleep") as sleep:
            publication.wait_published("d" * 40, "1.2.0", "c" * 40, expected_latest=2)
            sleep.assert_not_called()

    def test_manual_recovery_and_retained_attempt_cannot_change(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            info = {"pr": 7, "producer_run": 42, "producer_attempt": 2, "landed": "a" * 40, "version": "1.2.3"}
            lifecycle.write_json(directory / "candidate.json", info)
            with patch.dict(os.environ, {"GITHUB_EVENT_NAME": "workflow_dispatch", "GITHUB_REF": "refs/heads/main", "RELEASE_PR": "7"}), \
                    patch.object(merged_pr, "inspect", return_value=info) as inspect, patch.object(merged_pr, "output"), \
                    patch("sys.argv", ["merged_pr.py", "publish-input", "--input", temp]):
                self.assertEqual(merged_pr.requested_pr(), 7)
                merged_pr.main()
                inspect.assert_called_once_with(7, 42)
                inspect.return_value = {**info, "producer_attempt": 3}
                with self.assertRaisesRegex(lifecycle.ReleaseError, "attempt or source changed"):
                    merged_pr.main()
            for ref, number in (("refs/heads/other", "7"), ("refs/heads/main", "0"), ("refs/heads/main", "7;false")):
                with patch.dict(os.environ, {"GITHUB_EVENT_NAME": "workflow_dispatch", "GITHUB_REF": ref, "RELEASE_PR": number}), \
                        self.assertRaises(lifecycle.ReleaseError):
                    merged_pr.requested_pr()

    def test_partial_and_completed_publication_never_resign_or_move_tag(self):
        for state in (None, {"id": 1}):
            with self.subTest(complete=bool(state)), \
                    patch.object(publication, "preflight", return_value=("a" * 40, state, {})), \
                    patch.object(publication, "verify_published_commit"), patch.object(publication, "previous_tag", return_value=None), \
                    patch.object(publication, "blockers"), patch.object(publication, "repository", return_value=metadata.REPOSITORY), \
                    patch.object(publication, "wait_published") as wait, \
                    patch.object(publication, "latest_release", return_value=None), \
                    patch.object(signing, "signing_session") as sign, patch.object(publication, "git") as git, \
                    patch.object(lifecycle, "command") as command:
                publication.publish("b" * 40, "1.2.3")
                sign.assert_not_called()
                git.assert_not_called()
                self.assertEqual(command.call_count, int(state is None))
                self.assertEqual(wait.call_count, int(state is None))
                if state is None:
                    self.assertIn("--generate-notes", command.call_args.args[0])
                    self.assertIn("--latest", command.call_args.args[0])
                    self.assertNotIn("--draft", command.call_args.args[0])

    def test_publication_polls_until_remote_tag_release_and_latest_converge(self):
        target, source = "a" * 40, "b" * 40
        row = {"id": 1}
        with patch.object(publication, "remote_tags", return_value={}), \
                patch.object(publication, "existing_target", side_effect=[
                    lifecycle.ReleaseError("Temporary tag visibility failure"), target, target, target]), \
                patch.object(publication, "release_state", side_effect=[None, row, row]), \
                patch.object(publication, "api", side_effect=[{"id": 2}, {"id": 1}]) as api, \
                patch.object(publication.time, "sleep") as sleep:
            publication.wait_published(source, "1.2.3", target)
            self.assertEqual(sleep.call_count, 3)
            self.assertTrue(all(call.args == (2,) for call in sleep.call_args_list))
            self.assertTrue(all(call.args == ("releases/latest",) for call in api.call_args_list))

    def test_publication_stops_after_five_failed_verifications(self):
        for condition in ("tag", "release", "latest", "api"):
            with self.subTest(condition=condition), \
                    patch.object(publication, "remote_tags", return_value={}), \
                    patch.object(publication, "existing_target", return_value="wrong" if condition == "tag" else "a" * 40) as tag, \
                    patch.object(publication, "release_state", return_value=None if condition == "release" else {"id": 1}), \
                    patch.object(publication, "api", return_value={"id": 2}) as api, \
                    patch.object(publication.time, "sleep") as sleep:
                if condition == "api":
                    api.side_effect = lifecycle.ReleaseError("Simulated API outage")
                with self.assertRaises(lifecycle.ReleaseError):
                    publication.wait_published("b" * 40, "1.2.3", "a" * 40)
                self.assertEqual(tag.call_count, 5)
                self.assertEqual(sleep.call_count, 4)

    def test_release_state_rejects_conflicting_remote_releases_and_accepts_newer_latest(self):
        row = {"id": 1, "tag_name": "v1.2.3", "name": "v1.2.3", "draft": False, "prerelease": False, "immutable": True}
        with patch.object(publication, "repository", return_value=metadata.REPOSITORY):
            for change, target in (({"draft": True}, "a" * 40), ({"name": "other"}, "a" * 40),
                                   ({"immutable": False}, "a" * 40), ({"immutable": None}, "a" * 40), ({}, None)):
                with patch.object(lifecycle, "releases", return_value=[{**row, **change}]), self.assertRaises(lifecycle.ReleaseError):
                    publication.release_state("1.2.3", target)
            with patch.object(lifecycle, "releases", return_value=[row]), \
                    patch.object(publication, "api", return_value={"id": 2, "tag_name": "v1.3.0"}):
                self.assertEqual(publication.release_state("1.2.3", "a" * 40), row)

    def test_blockers_and_api_errors_stop_before_signing(self):
        with patch.object(publication, "source_version", return_value="1.2.3"), \
                patch.object(publication, "repository", return_value=metadata.REPOSITORY), \
                patch.object(publication.check_blockers, "check", return_value=1), \
                patch.object(signing, "signing_session") as session:
            with self.assertRaises(lifecycle.ReleaseError):
                publication.preflight("a" * 40, "1.2.3")
            session.assert_not_called()

    def test_workflows_use_full_release_checks_and_trusted_publication_only(self):
        root = test_lifecycle.ROOT / ".github/workflows"
        pr = (root / "release-pr.yml").read_text()
        checks = (root / "release-checks.yml").read_text()
        publisher = (root / "release-publish.yml").read_text()
        self.assertIn("ref: ${{ github.event.pull_request.base.sha }}", pr)
        self.assertIn("uses: ./.github/workflows/tests.yml", checks)
        self.assertNotIn("secrets.", pr + checks)
        self.assertIn("merged_pr.py publish-input", publisher)
        self.assertIn("GH_TOKEN: ${{ github.token }}", publisher)
        self.assertNotIn("PUBLISHER_TOKEN", publisher)
        self.assertNotIn("workflow_run:", publisher)
        self.assertNotIn("publish-docs:", publisher)
        queue = (root / "release-queue.yml").read_text()
        candidate = queue.split("  candidate:\n", 1)[1].split("  ordinary:\n", 1)[0]
        self.assertIn("      checks: read", candidate)


class SettingsTests(unittest.TestCase):
    def test_queue_and_publisher_token_are_not_required(self):
        responses = {
            "rules/branches/main": [{"type": "pull_request", "parameters": {"required_approving_review_count": 1}}],
            "environments/release": {"protection_rules": [], "deployment_branch_policy": {"custom_branch_policies": True}},
            "environments/release/deployment-branch-policies": {"branch_policies": [{"name": "main", "type": "branch"}]},
            "environments/release/secrets": {"secrets": [{"name": name} for name in ("GPG_PRIVATE_KEY", "GPG_PASSPHRASE")]},
            "immutable-releases": {"enabled": True},
            "rulesets?includes_parents=true": [{"target": "tag", "enforcement": "active", "id": 1}],
            "rulesets/1": {"conditions": {"ref_name": {"include": ["refs/tags/v*"], "exclude": []}},
                           "bypass_actors": [], "rules": [{"type": "update"}, {"type": "deletion"}]},
        }
        def response(endpoint):
            return responses[endpoint.replace("&per_page=100&page=1", "").replace("?per_page=100&page=1", "")]

        with patch.object(metadata, "api", side_effect=response):
            self.assertEqual(check_settings.findings(), [])
            responses["rulesets/1"]["conditions"]["ref_name"]["include"] = ["~ALL"]
            self.assertEqual(check_settings.findings(), [])
            # A queue rule beyond the first page must still enforce its checks.
            def paginated(endpoint):
                if endpoint == "rules/branches/main?per_page=100&page=1":
                    return responses["rules/branches/main"] * 100
                if endpoint == "rules/branches/main?per_page=100&page=2":
                    return [{"type": "merge_queue", "parameters": {}}]
                return response(endpoint)

            with patch.object(metadata, "api", side_effect=paginated):
                self.assertTrue(any("Release queue validation" in problem for problem in check_settings.findings()))

    def test_settings_pagination_preserves_wrapped_and_bare_lists(self):
        for endpoint, key in (("rules/branches/main", None), ("rulesets?includes_parents=true", None),
                              ("environments/release/secrets", "secrets"),
                              ("environments/release/deployment-branch-policies", "branch_policies")):
            with self.subTest(endpoint=endpoint):
                first, second = [{"name": str(i)} for i in range(100)], [{"name": "later"}]
                pages = [{key: page} if key else page for page in (first, second)]
                with patch.object(metadata, "api", side_effect=pages) as api:
                    self.assertEqual(check_settings.list_items(endpoint, key), first + second)
                    separator = "&" if "?" in endpoint else "?"
                    self.assertEqual([call.args[0] for call in api.call_args_list],
                                     [f"{endpoint}{separator}per_page=100&page={page}" for page in (1, 2)])


if __name__ == "__main__":
    unittest.main()
