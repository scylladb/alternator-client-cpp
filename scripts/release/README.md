# Releases from validated release PRs

A version-only release PR runs the full C++ validation before review and merge.
After it merges, trusted default-branch helpers verify its successful validation
and exact landed tree, create a publisher-signed replacement commit, and publish
one signed tag and GitHub release. The native merge queue is optional.

## Prepare a release

1. Land code, documentation and release tooling through ordinary reviewed PRs.
   Review merged PR classifications using the [release notes policy](../../.github/RELEASE_NOTES.md).
   Resolve open issues and PRs labelled `release-blocker`, including the policy
   requirements in issue #62 before removing its blocker label.
2. Start `release/X.Y.Z` from current `main` and prepare the version:

   ```sh
   git switch -c release/0.1.0 origin/main
   python3 scripts/release/native_queue.py prepare --version 0.1.0
   git add VERSION
   git commit -m 'Prepare v0.1.0 release'
   ```

3. Open the PR against `main`. Keep exactly one commit changing only the regular
   `VERSION` file, with a final newline. Versions are stable canonical `X.Y.Z`,
   without a leading `v`, leading zeroes, build metadata or a prerelease suffix.
   The first release can replace `0.1.0-SNAPSHOT` with `0.1.0`; later versions must
   increase beyond existing stable tags.
4. Wait for **Release PR validation** and ordinary PR checks, obtain the required
   independent approval, then rebase-merge the PR, through the queue if enabled.
   If `main` changes the resulting tree, update the release branch and rerun
   validation. Publication requires the landed tree to equal the validated head.

`VERSION` remains the only version metadata. CMake reads it to generate the
numeric package version and the full public header/user-agent version. Unlike
Go module installation examples, this repository's README and CMake templates
need no per-release version edits. Prerelease versions would require a separate
change to the CMake version contract. Publication does not create a snapshot bump.

## Validation and publication

**Release PR** uses trusted base helpers to reject changes outside `VERSION` and
requires the PR merge tree to equal the prepared head tree. It runs release helper
and release-note tests, core/AWS builds, warning/license checks, unit and cluster
integration tests, installation, and downstream CMake consumers from both local
archive formats. Validation jobs never enter the `release` environment or receive
signing credentials. Optional **Release queue** checks the prospective queue tree
using the same release checks and requires successful **Release PR validation**
on the exact upstream PR head before accepting a release entry. Ordinary groups,
including development `-SNAPSHOT` version bumps, run normal CI.

**Release publication** starts from `pull_request_target: closed` when an upstream
`release/X.Y.Z` PR merges. Trusted code verifies the single metadata commit,
first-parent landing, exact tree, successful upstream **Release PR** workflow and
**Release PR validation** job on that head. It records the PR head, landed commit,
tree, validation run and attempt in `release-landed` for 90 days, then verifies
that same identity again before publication. Later changes on `main` do not enter
the release. Publication reuses validation instead of repeating the build suite.

The publisher replaces the landed metadata commit in the release history with a
signed commit that has the same parent and tree. Both author and committer are
`ScyllaDB Publisher <publish.code@scylladb.com>`. The original metadata commit is
absent from the signed replacement's ancestry. `main` keeps its original history;
only the signed annotated `vX.Y.Z` tag publishes the signed replacement.

GitHub must report both the commit and tag as verified. The publisher creates one
immutable stable GitHub release, marks it Latest, and generates notes from the preceding
release tag. After creation, publication verifies the remote tag, release state
and Latest selection up to five times, two seconds apart, to allow GitHub's state
to converge. A newly created stable release must become Latest; recovery of an
older partial or completed release preserves a newer stable Latest release.

Release-note boundaries accept ordinary tags whose commits precede the signed
replacement. For publisher commits outside that ancestry, selection verifies the
signature, identity, parent and tree against the `Validated-source` trailer and
requires that source to precede the new release. Unusable nonancestor candidates
are skipped. An existing history with no matching predecessor fails visibly;
the first release, with no earlier version tags, needs no notes-start tag. This
boundary is checked during validation and again before signing or pushing a tag.

The release provides GitHub's generated source `.tar.gz` and `.zip` downloads.
There are no uploaded archives, detached signatures, checksums, manifests or Git
bundles. Verify the signed Git commit and tag using the trusted certificate; see
[consumer instructions](../../README.md#source-releases). Local validation archive
names and bytes are not the GitHub-generated download format.

A future docs publisher belongs in a separate job depending on successful handoff
and publication, using the released `vX.Y.Z` tag. The workflow reserves that
location; documentation deployment is not implemented.

## GitHub configuration

Land the workflows before requiring their checks. Preserve PR review, linear
history and administrator policies, and require at least one approval. Rebase
merge release PRs. The native merge queue is optional; if enabled, use one build
and merge entry, rebase merges, a response timeout of at least 120 minutes, and
require **Release queue validation** from GitHub Actions (app ID `15368`).

Restrict the `release` environment to branch `main`; exclude PR and queue refs.
For automatic publication, configure no environment reviewers or wait timer.
Keep the protected signing-subkey export in `GPG_PRIVATE_KEY` and its nonempty
single-line passphrase in `GPG_PASSPHRASE`. These are the only required secrets.
The built-in `GITHUB_TOKEN` reads validation evidence, pushes the tag and creates
the release. No separate publisher token or branch-write bypass is needed.

GitHub must recognize the committed signing certificate and publisher email.
Tag rules must allow the Actions token to create `v*` tags. Keep the active tag
ruleset forbidding updates/deletion without bypass actors, and enable immutable
GitHub releases. The read-only audit cannot prove secret contents or every
server-side tag-creation rule:

```sh
GITHUB_REPOSITORY=scylladb/alternator-client-cpp python3 scripts/release/check_settings.py
```

Publication uses a non-cancelling FIFO queue. Blocker/API failures, changed
validation evidence, unsigned or conflicting tags and conflicting releases stop it.

## Recovery

Use **Re-run failed jobs** on the original publication run. The retained handoff
pins the original validation run and attempt. If that identity changes, create a
new handoff rather than silently selecting different evidence.

For a missed publication event, an expired handoff artifact, or a release PR
merged before deployment, dispatch from `main` with its merged PR number:

```sh
gh workflow run release-publish.yml --repo scylladb/alternator-client-cpp \
  --ref main -f pr=RELEASE_PR_NUMBER
```

Manual recovery performs the same merged-PR and successful-validation checks.
A published tag fixes the signed release commit: retries verify and reuse its
signature, publisher identity, message, parent and tree instead of signing a new
commit. Legacy signed children with the same identity contract remain recoverable.
If no remote tag exists, a retry may sign again; no published reference is replaced.
A tag without a release resumes release creation. A matching existing release is
reused, including after a newer stable release becomes Latest. Existing drafts or
conflicting metadata require investigation. API errors and push timeouts do not
establish absence: inspect remote state, then rerun. Never move/delete tags or
force-push `main` to recover.

If PR validation is rerun after a partial publication, its original PR head may
differ from the rebased landing. Validation accepts the existing signed tag only
after checking the signed source is a version-only commit on `main` with the exact
same tree. Publication still verifies the tag against that landed commit.

## Local checks

```sh
make test-release-signing test-release-notes
go run github.com/rhysd/actionlint/cmd/actionlint@v1.7.7 \
  -ignore 'unexpected key "queue" for "concurrency" section' \
  .github/workflows/tests.yml .github/workflows/release-pr.yml \
  .github/workflows/release-checks.yml .github/workflows/release-queue.yml \
  .github/workflows/release-publish.yml
```

Tests use disposable repositories, local remotes, temporary protected signing
keys and mocked GitHub APIs. Hosted CI runs the full C++ and cluster suites.
