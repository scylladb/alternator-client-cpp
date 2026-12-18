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

"""Source archives, exact tree verification and local validation evidence."""

import gzip
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import subprocess
import tarfile
import tempfile
import zipfile

import signing

STABLE = r"(0|[1-9][0-9]*)[.](0|[1-9][0-9]*)[.](0|[1-9][0-9]*)"
OID = r"[0-9a-f]{40}"


class ReleaseError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise ReleaseError(message)


def command(args, *, data=None, env=None, operation=None):
    # Captured failures must never print credential-bearing subprocess diagnostics.
    operation = operation or signing.command_operation(args)
    try:
        result = subprocess.run(args, input=data, capture_output=True, env=env, timeout=180)
    except subprocess.TimeoutExpired:
        raise ReleaseError(operation + " timed out; inspect remote state before recovery.") from None
    except OSError:
        raise ReleaseError(operation + " could not start; inspect remote state before recovery.") from None
    require(result.returncode == 0,
            f"{operation} failed (exit status {result.returncode}); inspect remote state before recovery.")
    return result.stdout


def git(*args, data=None, env=None):
    return command(["git", "-c", "core.hooksPath=/dev/null", *map(str, args)], data=data, env=env)


def oid(ref):
    return git("rev-parse", "--verify", ref).decode().strip()


def version(value):
    require(isinstance(value, str) and re.fullmatch(STABLE, value), "Expected stable version X.Y.Z")
    return tuple(map(int, value.split(".")))


def version_tree(baseline, value):
    require(re.fullmatch(OID, baseline), "Invalid baseline object")
    # A private index changes only VERSION and leaves the checkout/index untouched.
    with tempfile.TemporaryDirectory(prefix="release-index-") as temp:
        env = {**os.environ, "GIT_INDEX_FILE": str(Path(temp) / "index")}
        git("read-tree", baseline, env=env)
        blob = git("hash-object", "-w", "--stdin", data=(value + "\n").encode()).decode().strip()
        git("update-index", "--add", "--cacheinfo", "100644", blob, "VERSION", env=env)
        return git("write-tree", env=env).decode().strip()


def remote_refs():
    rows = git("ls-remote", "--refs", "origin", "refs/heads/main", "refs/tags/*").decode().splitlines()
    return dict((name, obj) for obj, name in (row.split() for row in rows))


def api(repository, endpoint, *args, operation="GitHub API request"):
    require(re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository), "Expected OWNER/REPOSITORY")
    return json.loads(command(["gh", "api", f"repos/{repository}/{endpoint}", *args], operation=operation))


def releases(repository):
    pages = api(repository, "releases?per_page=100", "--paginate", "--slurp", operation="GitHub release listing")
    require(isinstance(pages, list) and bool(pages) and all(isinstance(p, list) for p in pages),
            "Cannot verify existing releases")
    rows = [row for page in pages for row in page]
    require(all(isinstance(row, dict) and isinstance(row.get("tag_name"), str) for row in rows),
            "Cannot verify existing releases")
    return rows


def validate_plan(plan):
    require(isinstance(plan, dict) and set(plan) == {"baseline", "version", "tag", "tree"}, "Invalid release plan")
    version(plan["version"])
    require(all(isinstance(plan[k], str) and re.fullmatch(OID, plan[k]) for k in ("baseline", "tree")),
            "Invalid planned objects")
    require(plan["tag"] == "v" + plan["version"], "Invalid planned tag")
    require(version_tree(plan["baseline"], plan["version"]) == plan["tree"], "Validated release tree changed")
    minimum = git("show", plan["baseline"] + ":VERSION").decode().strip().removesuffix("-SNAPSHOT")
    require(version(plan["version"]) >= version(minimum), "Release version is below VERSION")
    return plan


def write_json(path, value):
    with Path(path).open("x") as stream:
        json.dump(value, stream, indent=2, sort_keys=True)
        stream.write("\n")


def read_plan(path):
    return validate_plan(json.loads(Path(path).read_text()))


def preview(plan, output):
    """Package the validated unsigned tree without signing, refs or publication."""
    validate_plan(plan)
    require(not any(os.environ.get(name) for name in (
        "RELEASE_GPG_PRIVATE_KEY", "RELEASE_GPG_PRIVATE_KEY_FILE", "RELEASE_GPG_PASSPHRASE",
        "RELEASE_GPG_PASSPHRASE_FILE", "GPG_PRIVATE_KEY", "GPG_PASSPHRASE")),
        "Preview must run without signing credentials")
    output = Path(output)
    output.mkdir(parents=True, exist_ok=False)
    archives = package(plan["tree"], plan["version"], output)
    (output / "SHA256SUMS").write_text("".join(f"{digest(path)}  {path.name}\n" for path in archives))
    write_json(output / "plan.json", plan)
    summary = (f"Unsigned release preview: **{plan['tag']}**\n\n"
               f"Baseline: `{plan['baseline']}`\n\nRelease tree: `{plan['tree']}`\n\n"
               "No signing credentials used; no refs or releases published.\n")
    (output / "SUMMARY.md").write_text(summary)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with Path(os.environ["GITHUB_STEP_SUMMARY"]).open("a") as stream:
            stream.write(summary)


def digest(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def asset_names(value):
    stem = "alternator-client-cpp-" + value
    unsigned = [stem + ".tar.gz", stem + ".zip", "SHA256SUMS"]
    return set(unsigned + [name + ".asc" for name in unsigned])


def package(ref, value, directory):
    version(value)
    # Archive a tree with a fixed timestamp so signing commits cannot change bytes.
    ref = oid(ref + "^{tree}")
    prefix = "alternator-client-cpp-" + value + "/"
    paths = [Path(directory) / (prefix[:-1] + suffix) for suffix in (".tar.gz", ".zip")]
    archive_args = ("-c", "core.attributesFile=/dev/null", "archive", "--mtime=2000-01-01T00:00:00Z")
    raw = git(*archive_args, "--format=tar", "--prefix=" + prefix, ref)
    with paths[0].open("xb") as stream:
        stream.write(gzip.compress(raw, mtime=0))
    with paths[1].open("xb") as stream:
        stream.write(git(*archive_args, "--format=zip", "--prefix=" + prefix, ref))
    for path in paths:
        verify_archive(path, ref, value)
    return paths


CHECKS = ("build", "lint", "unit", "integration", "packages", "helpers", "release-notes")


def verify_candidate(plan, directory):
    directory = Path(directory)
    require(read_plan(directory / "plan.json") == plan, "Candidate plan differs from selected release")
    names = sorted(name for name in asset_names(plan["version"]) if not name.endswith(".asc"))
    require({p.name for p in directory.iterdir()} == {*names, "plan.json", "SUMMARY.md"},
            "Unexpected candidate files")
    require(all(p.is_file() and not p.is_symlink() for p in directory.iterdir()), "Unsafe candidate file")
    # Recreate both formats without running source code; compare all archive bytes.
    with tempfile.TemporaryDirectory(prefix="release-candidate-check-") as temp:
        expected = package(plan["tree"], plan["version"], temp)
        for path in expected:
            require(digest(path) == digest(directory / path.name), "Candidate archive bytes differ")
        sums = "".join(f"{digest(p)}  {p.name}\n" for p in expected)
        require((directory / "SHA256SUMS").read_text() == sums, "Candidate checksums differ")
    return [directory / p.name for p in expected]


def workflow_identity():
    identity = {key: os.environ.get(name, "") for key, name in (
        ("repository", "GITHUB_REPOSITORY"), ("run_id", "GITHUB_RUN_ID"), ("attempt", "GITHUB_RUN_ATTEMPT"))}
    require(re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", identity["repository"])
            and all(re.fullmatch(r"[1-9][0-9]*", identity[k]) for k in ("run_id", "attempt")),
            "Missing workflow identity")
    return identity


def record_evidence(plan, candidate, output):
    archives = verify_candidate(plan, candidate)
    write_json(output, {"schema": 1, "plan": plan, "workflow": workflow_identity(),
                        "checks": {name: "success" for name in CHECKS},
                        "sha256": {p.name: digest(p) for p in [*archives, Path(candidate) / "SHA256SUMS"]}})


def verify_evidence(plan, candidate, evidence, current_run=False):
    record = json.loads(Path(evidence).read_text())
    require(isinstance(record, dict) and set(record) == {"schema", "plan", "workflow", "checks", "sha256"}
            and record["schema"] == 1 and record["plan"] == plan
            and record["checks"] == {name: "success" for name in CHECKS}, "Incomplete release test evidence")
    if current_run:
        require(record["workflow"] == workflow_identity(), "Test evidence belongs to another workflow run")
    names = {name for name in asset_names(plan["version"]) if not name.endswith(".asc")}
    require(record["sha256"] == {name: digest(Path(candidate) / name) for name in names},
            "Test evidence does not identify these candidate bytes")
    return record


def verify_archive(path, ref, value):
    prefix = "alternator-client-cpp-" + value + "/"
    expected = {}
    for row in git("ls-tree", "-rz", ref).split(b"\0"):
        if not row:
            continue
        meta, name = row.split(b"\t", 1)
        mode, kind, blob = meta.decode().split()
        require(kind == "blob" and mode in ("100644", "100755", "120000"), "Unsupported source tree entry")
        expected[prefix + name.decode()] = git("cat-file", "blob", blob)
    actual = {}
    def add(name, data):
        require(name.startswith(prefix) and ".." not in PurePosixPath(name).parts and name not in actual,
                "Unsafe or duplicate archive member")
        actual[name] = data
    if str(path).endswith(".tar.gz"):
        with tarfile.open(path, "r:gz") as archive:
            for member in archive:
                if member.isdir():
                    require(member.name == prefix[:-1] or member.name.startswith(prefix), "Unsafe archive directory")
                    continue
                require(member.isfile() or member.issym(), "Unsupported archive member")
                add(member.name, member.linkname.encode() if member.issym() else archive.extractfile(member).read())
    else:
        with zipfile.ZipFile(path) as archive:
            for member in archive.infolist():
                if member.is_dir():
                    require(member.filename.startswith(prefix), "Unsafe archive directory")
                    continue
                add(member.filename, archive.read(member))
    require(actual == expected, "Archive does not contain the exact tracked release source")
    require(actual.get(prefix + "VERSION") == (value + "\n").encode(), "Archive VERSION mismatch")


def verify_file(path):
    with signing.public_environment() as env:
        signing.verify_status(signing.gpg("--status-fd", "1", "--verify", str(path) + ".asc", path, env=env))


if __name__ == "__main__":
    raise SystemExit("Use publication.py through the merged release PR workflow")
