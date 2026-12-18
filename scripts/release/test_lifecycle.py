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
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import lifecycle
import signing
import validate
import test_signing

ROOT = Path(os.environ.get("RELEASE_LAUNCH_ROOT", Path(__file__).resolve().parents[2]))


class VersionTests(unittest.TestCase):
    def test_stable_versions(self):
        for value in ("", "01.2.3", "1.2", "v1.2.3", "1.2.3-rc.1", "1.2.3-SNAPSHOT",
                      "1.2.3\n", "1.2.3;exit", "$(false)", None):
            with self.subTest(value=value), self.assertRaises(lifecycle.ReleaseError):
                lifecycle.version(value)

    @unittest.skipUnless(shutil.which("cmake"), "CMake required")
    def test_cmake_uses_numeric_package_and_complete_macro_versions(self):
        with tempfile.TemporaryDirectory(prefix="release-cmake-version-") as temp:
            build = Path(temp) / "build"
            result = subprocess.run(["cmake", "-S", str(ROOT), "-B", str(build),
                "-DALTERNATOR_CLIENT_CPP_ENABLE_AWS=OFF", "-DALTERNATOR_CLIENT_CPP_BUILD_TESTS=OFF"],
                capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            full = (ROOT / "VERSION").read_text().strip()
            numeric = full.removesuffix("-SNAPSHOT")
            self.assertIn("CMAKE_PROJECT_VERSION:STATIC=" + numeric, (build / "CMakeCache.txt").read_text())
            header = build / "generated/include/scylladb/alternator/version.h"
            self.assertIn('#define SCYLLADB_ALTERNATOR_CLIENT_CPP_VERSION "' + full + '"', header.read_text())
            self.assertIn('set(PACKAGE_VERSION "' + numeric + '")',
                          (build / "scylladb-alternator-client-cpp-config-version.cmake").read_text())

    @unittest.skipUnless(shutil.which("cmake"), "CMake required")
    def test_cmake_rejects_malformed_version_before_configuring_source(self):
        with tempfile.TemporaryDirectory(prefix="release-cmake-invalid-") as temp:
            source = Path(temp)
            shutil.copyfile(ROOT / "CMakeLists.txt", source / "CMakeLists.txt")
            for value in ("1.2.3-rc.1", "01.2.3", "1.2.3;message(FATAL_ERROR injected)"):
                (source / "VERSION").write_text(value)
                result = subprocess.run(["cmake", "-S", str(source), "-B", str(source / "build")],
                                        capture_output=True, text=True, timeout=60)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("VERSION must contain", result.stderr)


class ApiTests(unittest.TestCase):

    def test_paginated_release_lookup_includes_later_drafts(self):
        pages = [[{"tag_name": "v0.0.1"}], [{"tag_name": "v1.2.3", "draft": True}]]
        with patch.object(lifecycle, "api", return_value=pages) as api:
            self.assertEqual(len(lifecycle.releases("owner/repo")), 2)
            self.assertIn("--paginate", api.call_args.args)
            self.assertIn("--slurp", api.call_args.args)
        for response in (None, [], [{}], [[{"tag_name": None}]]):
            with patch.object(lifecycle, "api", return_value=response), self.assertRaises(lifecycle.ReleaseError):
                lifecycle.releases("owner/repo")


class CommandTests(unittest.TestCase):

    def test_failures_name_safe_operations_without_command_values(self):
        secret = "credential-bearing-value"
        with patch.object(lifecycle.subprocess, "run", return_value=subprocess.CompletedProcess([], 7, b"", secret)):
            with self.assertRaises(lifecycle.ReleaseError) as error:
                lifecycle.git("push", "origin", secret)
        self.assertIn("Git push failed (exit status 7)", str(error.exception))
        self.assertNotIn(secret, str(error.exception))

    def test_timeouts_and_startup_errors_do_not_expose_exception_values(self):
        secret = "credential-bearing-value"
        for failure, expected in ((subprocess.TimeoutExpired([secret], 180, stderr=secret), "timed out"),
                                  (OSError(secret), "could not start")):
            with self.subTest(failure=type(failure).__name__), patch.object(lifecycle.subprocess, "run", side_effect=failure):
                with self.assertRaises(lifecycle.ReleaseError) as error:
                    lifecycle.command(["gh", "api", secret], operation="GitHub asset upload")
                self.assertIn("GitHub asset upload " + expected, str(error.exception))
                self.assertNotIn(secret, str(error.exception))


@unittest.skipUnless(shutil.which("gpg") and shutil.which("git"), "GnuPG and Git required")
class LifecycleTests(unittest.TestCase):
    setUpClass = classmethod(test_signing.SigningTests.setUpClass.__func__)
    tearDownClass = classmethod(test_signing.SigningTests.tearDownClass.__func__)
    repository = test_signing.SigningTests.repository
    session = test_signing.SigningTests.session

    def source(self, value="0.1.0-SNAPSHOT"):
        Path("VERSION").write_text(value + "\n")
        Path("README.md").write_text("source documentation\n")
        Path("LICENSE").write_text("license\n")
        signing.run(["git", "add", "."])
        signing.run(["git", "-c", "user.name=Initial", "-c", "user.email=initial@example.invalid",
                     "-c", "commit.gpgsign=false", "commit", "-qm", "Source"])
        os.environ["GITHUB_ACTIONS"] = "true"
        os.environ["GITHUB_REF"] = "refs/heads/main"
        os.environ["GITHUB_REPOSITORY"] = "owner/repo"
        os.environ["GITHUB_RUN_ID"] = "42"
        os.environ["GITHUB_RUN_ATTEMPT"] = "1"
        baseline = lifecycle.oid("HEAD")
        numeric = value.removesuffix("-SNAPSHOT")
        return {"baseline": baseline, "version": numeric, "tag": "v" + numeric,
                "tree": lifecycle.version_tree(baseline, numeric)}

    def remote(self, directory, baseline):
        remote = directory / "remote.git"
        lifecycle.git("init", "--bare", str(remote))
        lifecycle.git("remote", "add", "origin", str(remote))
        lifecycle.git("push", "origin", baseline + ":refs/heads/main")
        return remote

    def candidate(self, directory, plan):
        candidate, evidence = directory / "candidate", directory / "evidence.json"
        safe = {k: v for k, v in os.environ.items() if not k.startswith(("RELEASE_GPG_", "GPG_"))}
        with patch.dict(os.environ, safe, clear=True):
            lifecycle.preview(plan, candidate)
            lifecycle.record_evidence(plan, candidate, evidence)
        return candidate, evidence


    def test_unsigned_preview_packages_validated_tree_without_git_or_remote_changes(self):
        with self.repository() as directory:
            plan = self.source()
            self.remote(directory, plan["baseline"])
            before = lifecycle.git("show-ref")
            output = directory / "preview"
            safe = {k: v for k, v in os.environ.items() if not k.startswith(("RELEASE_GPG_", "GPG_"))}
            with patch.dict(os.environ, safe, clear=True), patch.object(signing, "signing_session") as session:
                lifecycle.preview(plan, output)
                session.assert_not_called()
            self.assertEqual(lifecycle.git("show-ref"), before)
            self.assertEqual(lifecycle.remote_refs(), {"refs/heads/main": plan["baseline"]})
            self.assertEqual({p.name for p in output.iterdir()}, {
                "alternator-client-cpp-0.1.0.tar.gz", "alternator-client-cpp-0.1.0.zip",
                "SHA256SUMS", "SUMMARY.md", "plan.json"})
            self.assertEqual(json.loads((output / "plan.json").read_text()), plan)
            for archive in output.glob("alternator-client-cpp-*"):
                lifecycle.verify_archive(archive, plan["tree"], plan["version"])
            self.assertEqual(lifecycle.git("status", "--porcelain"), b"")
            with patch.dict(os.environ, {"RELEASE_GPG_PASSPHRASE": "secret"}):
                with self.assertRaisesRegex(lifecycle.ReleaseError, "without signing credentials"):
                    lifecycle.preview(plan, directory / "bad-preview")
            self.assertFalse((directory / "bad-preview").exists())

    def test_candidate_bytes_are_reproducible_and_tampering_is_rejected(self):
        with self.repository() as directory:
            plan = self.source()
            candidate, evidence = self.candidate(directory, plan)
            archives = lifecycle.verify_candidate(plan, candidate)
            replica = directory / "replica"
            replica.mkdir()
            # A commit and its tree must produce identical archives regardless of commit metadata.
            commit = lifecycle.git("-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                                   "commit-tree", plan["tree"], "-p", plan["baseline"], "-m", "Candidate").decode().strip()
            regenerated = lifecycle.package(commit, plan["version"], replica)
            self.assertEqual([p.read_bytes() for p in archives], [p.read_bytes() for p in regenerated])
            archives[0].write_bytes(archives[0].read_bytes() + b"tampered metadata")
            with self.assertRaisesRegex(lifecycle.ReleaseError, "archive bytes differ"):
                lifecycle.verify_candidate(plan, candidate)
            with self.assertRaisesRegex(lifecycle.ReleaseError, "candidate bytes"):
                lifecycle.verify_evidence(plan, candidate, evidence)

    def test_evidence_rejects_failed_checks_and_different_workflow_before_signing(self):
        with self.repository() as directory:
            plan = self.source()
            candidate, evidence = self.candidate(directory, plan)
            original = json.loads(evidence.read_text())
            for change in ("failed", "missing", "run", "attempt", "plan"):
                record = json.loads(json.dumps(original))
                if change == "failed":
                    record["checks"]["integration"] = "failure"
                elif change == "missing":
                    del record["checks"]["integration"]
                elif change == "plan":
                    record["plan"]["baseline"] = "0" * 40
                else:
                    record["workflow"]["run_id" if change == "run" else "attempt"] = "99"
                evidence.write_text(json.dumps(record))
                with self.subTest(change=change), self.assertRaises(lifecycle.ReleaseError):
                    lifecycle.verify_evidence(plan, candidate, evidence, current_run=True)

    def test_validation_tests_extracted_archives_and_records_only_complete_success(self):
        with self.repository() as directory:
            plan = self.source()
            candidate, _ = self.candidate(directory, plan)
            safe = {k: v for k, v in os.environ.items() if not k.startswith(("RELEASE_GPG_", "GPG_"))}
            for failure in (True, False):
                evidence = directory / ("failed.json" if failure else "success.json")
                commands = []
                def run(args, **kwargs):
                    commands.append(args)
                    if "package_check.py" not in " ".join(map(str, args)):
                        self.assertEqual((kwargs["cwd"] / "VERSION").read_text(), plan["version"] + "\n")
                    if failure and "test-integration" in args:
                        raise subprocess.CalledProcessError(1, args)
                with patch.dict(os.environ, safe, clear=True), patch.object(validate, "run", side_effect=run):
                    if failure:
                        with self.assertRaises(subprocess.CalledProcessError):
                            validate.validate(candidate / "plan.json", candidate, evidence)
                        self.assertFalse(evidence.exists())
                    else:
                        validate.validate(candidate / "plan.json", candidate, evidence)
                        lifecycle.verify_evidence(plan, candidate, evidence, current_run=True)
                        flattened = [" ".join(map(str, args)) for args in commands]
                        for mandatory in ("make build", "make check", "make test-unit", "make test-integration",
                                          "unittest discover", "package_check.py"):
                            self.assertTrue(any(mandatory in cmd for cmd in flattened), mandatory)
                self.assertIn("scylla-stop", commands[-1])


class ValidationTests(unittest.TestCase):
    def test_validation_rejects_signing_credentials_before_children(self):
        with patch.object(lifecycle, "read_plan", return_value={}), \
                patch.dict(os.environ, {"RELEASE_GPG_PASSPHRASE": "do-not-disclose"}), \
                patch.object(subprocess, "run") as child:
            with self.assertRaises(lifecycle.ReleaseError):
                validate.validate("plan.json", "candidate", "evidence.json")
            child.assert_not_called()

    def test_native_queue_separates_validation_from_credentials_and_publication(self):
        queue = (ROOT / ".github/workflows/release-queue.yml").read_text()
        publish = (ROOT / ".github/workflows/release-publish.yml").read_text()
        self.assertIn("  merge_group:", queue)
        self.assertNotIn("workflow_dispatch:", queue)
        self.assertNotIn("secrets.", queue)
        self.assertNotIn("environment: release", queue)
        self.assertIn("name: Release queue validation", queue)
        self.assertIn("  pull_request_target:", publish)
        self.assertIn("types: [closed]", publish)
        self.assertNotIn("workflow_run:", publish)
        self.assertIn("queue: max", publish)
        self.assertIn("cancel-in-progress: false", publish)
        self.assertNotIn("make ", publish)
        self.assertNotIn("PUBLISHER_TOKEN", publish)
        self.assertNotIn("release-signed", publish)
        self.assertIn("merged_pr.py publish-input", publish)
        self.assertIn("publication.py publish", publish)
        for obsolete in ("release.yml", "release-dry-run.yml", "release-candidate.yml"):
            self.assertFalse((ROOT / ".github/workflows" / obsolete).exists())


if __name__ == "__main__":
    unittest.main()
