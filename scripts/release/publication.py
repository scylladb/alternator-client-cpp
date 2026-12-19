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

"""Publish a signed replacement commit and tag; recover from immutable remote tags."""

import argparse
import os
import re
import sys
import time

import check_blockers
import lifecycle as release
from native_queue import api, fetch, git, repository, require, sha, source_version, validate_diff
import signing

PUBLISHER_NAME = "ScyllaDB Publisher"
PUBLISHER_EMAIL = "publish.code@scylladb.com"


def blockers():
    require(check_blockers.check(repository()) == 0, "Open release blockers")


def source_parent(source):
    parents = git("show", "-s", "--format=%P", sha(source)).split()
    require(len(parents) == 1, "Validated release source must have exactly one parent")
    return parents[0]


def message(source, value):
    return f"Release v{value}\n\nValidated-source: {source}"


def verify_release_commit(source, target, value):
    sha(target)
    parent = source_parent(source)
    # Accept already published signed children for recovery; new commits replace metadata.
    require(git("show", "-s", "--format=%P", target) in (parent, source), "Release commit parent changed")
    require(git("rev-parse", target + "^{tree}") == git("rev-parse", source + "^{tree}"),
            "Release commit tree differs from validated source")
    identity = "\n".join([PUBLISHER_NAME, PUBLISHER_EMAIL, PUBLISHER_NAME, PUBLISHER_EMAIL, message(source, value)])
    require(git("show", "-s", "--format=%an%n%ae%n%cn%n%ce%n%B", target) == identity,
            "Release commit publisher identity or message changed")
    signing.verify_commit(target)


def remote_tags():
    rows = git("ls-remote", "--refs", "origin", "refs/tags/v*").splitlines()
    return {ref.removeprefix("refs/tags/"): sha(obj) for obj, ref in (row.split() for row in rows)}


def existing_target(source, value, tags, candidate=False):
    tag = "v" + value
    if tag not in tags:
        return None
    fetch(f"refs/tags/{tag}:refs/tags/{tag}")
    require(git("rev-parse", "refs/tags/" + tag) == tags[tag], "Remote tag changed during inspection")
    target = git("rev-parse", "refs/tags/" + tag + "^{commit}")
    signing.verify_tag(tag, target)
    if candidate:
        # A rebased PR/queue candidate may name a different commit from the
        # signed source. Only validation accepts that equivalent landed tree.
        landed = sha(git("show", "-s", "--format=%(trailers:key=Validated-source,valueonly)", target))
        fetch("+refs/heads/main:refs/remotes/origin/main")
        require(landed in git("rev-list", "--first-parent", "refs/remotes/origin/main").splitlines(),
                "Signed source must land on main's first-parent history")
        require(git("rev-parse", source + "^{tree}") == git("rev-parse", landed + "^{tree}"),
                "Candidate tree differs from the signed landed source")
        require(validate_diff(source_parent(landed), landed) == value, "Signed source metadata changed")
        source = landed
    verify_release_commit(source, target, value)
    remote = api("git/tags/" + tags[tag])
    require(remote["tag"] == tag and remote["verification"]["verified"] is True
            and remote["object"]["type"] == "commit" and remote["object"]["sha"] == target,
            "GitHub must report the exact signed annotated tag as verified")
    return target


def release_state(value, target):
    matches = [row for row in release.releases(repository()) if row["tag_name"] == "v" + value]
    require(len(matches) <= 1, "Release identity is ambiguous")
    if not matches:
        return None
    row = matches[0]
    require(target is not None and row["name"] == "v" + value and not row["draft"] and not row["prerelease"]
            and row.get("immutable") is True,
            "Existing release conflicts with the signed tag or expected metadata")
    latest = api("releases/latest")
    if latest["id"] != row["id"]:
        latest_tag = latest["tag_name"]
        require(re.fullmatch("v" + release.STABLE, latest_tag)
                and release.version(latest_tag[1:]) > release.version(value),
                "Stable release must be Latest or superseded by a newer stable release")
    return row


def preflight(source, value, landed=False):
    repository()
    release.version(value)
    require(source_version(source) == value, "Source VERSION differs from requested release")
    if landed:
        source_parent(source)
        fetch("+refs/heads/main:refs/remotes/origin/main")
        require(source in git("rev-list", "--first-parent", "refs/remotes/origin/main").splitlines(),
                "Release source must be on main's first-parent history")
    blockers()
    tags = remote_tags()
    target = existing_target(source, value, tags, candidate=not landed)
    # Verified older tags remain recoverable after a newer release is published.
    state = release_state(value, target)
    if target is None:
        for tag in tags:
            if tag != "v" + value and re.fullmatch("v" + release.STABLE, tag):
                require(release.version(value) > release.version(tag[1:]), "Release version must exceed stable tags")
    if state is None:
        previous_tag(source, value, tags)
    return target, state, tags


def verify_published_commit(target):
    info = api("commits/" + target)
    require(info["sha"] == target and info["commit"]["verification"]["verified"] is True
            and all(info["commit"][role]["name"] == PUBLISHER_NAME
                    and info["commit"][role]["email"] == PUBLISHER_EMAIL for role in ("author", "committer")),
            "GitHub must verify the release commit with the trusted publisher identity")


def create_commit(source, value, env):
    env = {**env, "GIT_AUTHOR_NAME": PUBLISHER_NAME, "GIT_AUTHOR_EMAIL": PUBLISHER_EMAIL,
           "GIT_COMMITTER_NAME": PUBLISHER_NAME, "GIT_COMMITTER_EMAIL": PUBLISHER_EMAIL}
    target = release.git("commit-tree", "-S", git("rev-parse", source + "^{tree}"),
                         "-p", source_parent(source), "-m", message(source, value), env=env).decode().strip()
    verify_release_commit(source, target, value)
    return target


def previous_tag(source, value, tags):
    history = set(git("rev-list", sha(source) + "^@").splitlines())
    candidates = sorted((tag for tag in tags if re.fullmatch("v" + release.STABLE, tag)
                         and release.version(tag[1:]) < release.version(value)),
                        key=lambda tag: release.version(tag[1:]), reverse=True)
    for tag in candidates:
        fetch(f"refs/tags/{tag}:refs/tags/{tag}")
        target = git("rev-parse", "refs/tags/" + tag + "^{commit}")
        if target in history:
            return tag
        validated = git("show", "-s", "--format=%(trailers:key=Validated-source,valueonly)", target)
        if not re.fullmatch(release.OID, validated):
            continue
        try:
            signing.verify_tag(tag, target)
            verify_release_commit(validated, target, tag[1:])
        except (release.ReleaseError, signing.SigningError):
            continue
        if validated in history:
            return tag
    require(not candidates, "No preceding release tag matches the validated source history")
    # The first release has no preceding version from which to generate notes.
    return None


def latest_release():
    rows = release.releases(repository())
    if not any(not row["draft"] and not row["prerelease"] for row in rows):
        return None
    return api("releases/latest")


def wait_published(source, value, target, expected_latest=None):
    for attempt in range(5):
        try:
            require(existing_target(source, value, remote_tags()) == target, "Published tag differs")
            row = release_state(value, target)
            require(row is not None, "Published release is not visible yet")
            require(api("releases/latest")["id"] == (row["id"] if expected_latest is None else expected_latest),
                    "Release Latest selection changed")
            return
        except (release.ReleaseError, signing.SigningError):
            if attempt == 4:
                raise
        time.sleep(2)


def publish(source, value):
    target, state, tags = preflight(source, value, landed=True)
    if target is None:
        # No remote tag fixes the signature yet. A failed push is resolved by re-reading remote state.
        with signing.signing_session() as env:
            target = create_commit(source, value, env)
            release.git("tag", "-s", "-m", "v" + value, "v" + value, target, env=env)
        signing.verify_tag("v" + value, target)
        blockers()
        git("-c", "credential.helper=", "-c", "credential.helper=!gh auth git-credential", "push", "--no-follow-tags",
            "https://github.com/" + repository() + ".git", f"refs/tags/v{value}:refs/tags/v{value}")
        # Verify remote tag and commit before creating the GitHub release.
        require(existing_target(source, value, remote_tags()) == target, "Published tag differs")
    verify_published_commit(target)
    if state is not None:
        return
    previous = previous_tag(source, value, tags)
    latest = latest_release()
    superseded = latest is not None and re.fullmatch("v" + release.STABLE, latest["tag_name"]) \
        and release.version(latest["tag_name"][1:]) > release.version(value)
    blockers()
    args = ["gh", "release", "create", "v" + value, "--repo", repository(), "--verify-tag", "--generate-notes",
            "--target", target, "--title", "v" + value, "--latest=false" if superseded else "--latest"]
    if previous:
        args.extend(["--notes-start-tag", previous])
    release.command(args, operation="GitHub release creation")
    wait_published(source, value, target, expected_latest=latest["id"] if superseded else None)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["preflight", "publish"])
    parser.add_argument("--source", required=True)
    parser.add_argument("--version", required=True)
    args = parser.parse_args()
    try:
        if args.command == "publish":
            require(os.environ.get("GITHUB_REF") == "refs/heads/main", "Publish only from trusted main")
            publish(sha(args.source), args.version)
        else:
            preflight(sha(args.source), args.version)
        return 0
    except (release.ReleaseError, signing.SigningError) as error:
        print(str(error), file=sys.stderr)
        return 1
    except Exception as error:
        print(f"Release {args.command} failed ({type(error).__name__}); inspect original run and remote state.", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
