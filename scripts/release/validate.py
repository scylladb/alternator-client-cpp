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

"""Run validation in an unsigned source candidate without production credentials."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import tarfile

import lifecycle

TOOLS = Path(__file__).resolve().parent


def run(*args, **kwargs):
    return subprocess.run(*args, **kwargs)


def validate(plan_path, candidate, evidence):
    plan_path = Path(plan_path).resolve()
    candidate = Path(candidate).resolve()
    evidence = Path(evidence).resolve()
    launch_root = Path.cwd()
    plan = lifecycle.read_plan(plan_path)
    lifecycle.require(not any(os.environ.get(name) for name in (
        "RELEASE_GPG_PRIVATE_KEY", "RELEASE_GPG_PRIVATE_KEY_FILE", "RELEASE_GPG_PASSPHRASE",
        "RELEASE_GPG_PASSPHRASE_FILE", "GPG_PRIVATE_KEY", "GPG_PASSPHRASE")),
        "Validation must run without signing credentials")
    archives = lifecycle.verify_candidate(plan, candidate)
    with tempfile.TemporaryDirectory(prefix="release-validation-") as temp:
        root = Path(temp)
        with tarfile.open(archives[0]) as archive:
            archive.extractall(root, filter="data")
        source = root / ("alternator-client-cpp-" + plan["version"])
        env = {**os.environ, "RELEASE_LAUNCH_ROOT": str(source)}
        def guarded(*args, cwd=source):
            run([sys.executable, str(TOOLS / "guard.py"), "run", *args], cwd=cwd, env=env, check=True)
        try:
            guarded(sys.executable, "-m", "unittest", "discover", "-s", str(TOOLS), "-p", "test_*.py", "-v")
            guarded("make", "test-release-notes")
            guarded("make", "build", "BUILD_CMAKE_FLAGS=-DALTERNATOR_CLIENT_CPP_REQUIRE_AWS=ON")
            guarded("make", "check")
            guarded("make", "test-unit", "BUILD_CMAKE_FLAGS=-DALTERNATOR_CLIENT_CPP_REQUIRE_AWS=ON")
            guarded("make", "test-integration")
            guarded(sys.executable, str(TOOLS / "package_check.py"), "--plan", str(plan_path),
                    "--candidate", str(candidate), cwd=launch_root)
            # Check tracked source after tests; build products are intentionally excluded.
            for row in lifecycle.git("ls-tree", "-rz", plan["tree"]).split(b"\0"):
                if not row:
                    continue
                meta, name = row.split(b"\t", 1)
                path = source / name.decode()
                actual = os.readlink(path).encode() if path.is_symlink() else path.read_bytes()
                lifecycle.require(actual == lifecycle.git("cat-file", "blob", meta.decode().split()[2]),
                                  "Validation modified candidate source")
        finally:
            run([sys.executable, str(TOOLS / "guard.py"), "run", "make", "scylla-stop"], cwd=source, env=env)
    lifecycle.record_evidence(plan, candidate, evidence)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plan", required=True)
    parser.add_argument("--candidate", required=True)
    parser.add_argument("--evidence", required=True)
    args = parser.parse_args()
    validate(args.plan, args.candidate, args.evidence)
