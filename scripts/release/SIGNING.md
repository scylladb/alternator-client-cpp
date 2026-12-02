# Releases and signing

## Operator lifecycle

Stable releases are dispatched from `main` using **Release** (`release.yml`) or
**Release dry run** (`release-dry-run.yml`). Tag pushes do not publish releases.
Historical releases and prereleases are outside this workflow. Start from a clean,
reviewed `main` revision; if remote `main` advances, start validation again.

`VERSION` initially contains `0.1.0-SNAPSHOT`. CMake uses its numeric `X.Y.Z`
portion for project and installed-package compatibility. The existing public
version macro and user agent use the complete value, including `-SNAPSHOT`.
Both workflows expose an optional `release-version` string input, for example
`v1.1.0`; leaving it empty selects the next patch after the
highest stable root `vX.Y.Z` tag (module and prerelease tags are ignored). Before
the first stable tag, supply an explicit `release-version`; empty input fails
closed.
Explicit numeric `X.Y.Z` remains accepted by the local helpers. Versions must
have no leading zeroes, be at least numeric `VERSION`, and be unused by local or
remote tags and GitHub releases. The credentialed real release also rejects
drafts. Read-only validation cannot list drafts, so success does not establish
that no draft exists.

Both workflows always run project unit and integration tests, helper tests,
AWS and core builds, warning and license checks, archive verification,
installation, and downstream core/AWS CMake consumer builds. Workflow-level
`repository-release` concurrency serializes complete real and preview runs with
`cancel-in-progress: false`. Real release validation uses read-only permissions
and no production signing credentials, then requests protected `release`
environment approval. Dry runs require neither production secrets nor approval.

Both entry points call the same candidate workflow. It creates an unsigned tree
whose only change is `VERSION=X.Y.Z`, records the baseline and tree, and packages
both source formats **before testing**. Archives use a fixed timestamp and tree
identity, so signing commit metadata cannot change their bytes. The immutable
`release-candidate-RUN-ATTEMPT` artifact contains both archives, `SHA256SUMS`,
`plan.json` and `SUMMARY.md`.

A separate job downloads that artifact, compares both archives byte for byte with
the selected tree, and runs the complete build, lint, unit and integration suites
on the extracted source. Installation and downstream CMake consumer checks build
both downloaded archive formats with and without the AWS adapter. No test-skip
input is exposed. Only complete success creates
`release-evidence-RUN-ATTEMPT`, containing `test-evidence.json`: the selected plan,
workflow run and attempt, every required check result and all candidate hashes.
Open issues **and pull requests** labelled `release-blocker` stop real releases
before validation, after validation, after approval, before the atomic push and
immediately before publishing the draft. Pagination and API errors fail closed.
Dry runs skip blocker checks.

After one protected environment approval, a fresh runner downloads the tested
candidate and successful evidence from the same run and attempt. It verifies the
plan, exact archive bytes, checksums and all evidence before signing. GitHub
publication uses `GITHUB_TOKEN` with Contents write and Issues/Pull requests read
permissions only in this job. No publisher App, App private key or ruleset-ID
variables are needed. Repository policy remains configured in GitHub settings.
Only trusted launch helpers run in the credentialed job; no source build commands,
selected-source hooks, executables or caches run there. Preparation creates:

1. A signed commit containing `VERSION=X.Y.Z`, directly on the recorded baseline.
2. A signed annotated `vX.Y.Z` tag on the release commit.
3. A signed development commit containing `X.Y.(Z+1)-SNAPSHOT`, directly on the
   release commit.

Public-key-only verification independently checks both signatures, the exact parent
chain, the tag object/name/target and both complete version-only trees. Source
archives are copied from the tested candidate with a common
`alternator-client-cpp-X.Y.Z/` root. Exactly six public assets are published:

- `alternator-client-cpp-X.Y.Z.tar.gz` and its `.asc` signature.
- `alternator-client-cpp-X.Y.Z.zip` and its `.asc` signature.
- `SHA256SUMS` and its `.asc` signature.

The archives contain tracked source, build files, documentation and licenses.
They contain no compiled binaries. Before any remote changes, Actions must retain
`release-recovery-VERSION-RUN-ATTEMPT`: `history.bundle` (the exact signed Git
objects), those six assets, `test-evidence.json`, and `manifest.json` plus its
detached signature. The signed manifest identifies the baseline, release/development
commits, tree, tag object and SHA-256 hashes of the bundle, test evidence and all
assets. Candidate, evidence, recovery and validation log artifacts are retained for
90 days. Download recovery evidence and keep it until publication is reconciled.

Real publication rechecks blockers, unused version and remote `main`, then pushes
the development commit and tag together with `git push --atomic`, without force.
It creates a new GitHub **draft** with generated notes, uploads all six assets,
checks names, states, sizes and server SHA-256 digests, rechecks blockers and refs,
and publishes the draft. It requires immutable publication. This follows
[GitHub's draft-first release sequence](https://docs.github.com/en/repositories/releasing-projects-on-github/managing-releases-in-a-repository).
Dry runs use the same candidate packaging and complete validation jobs, including
successful evidence, without entering the publication job. No signing session,
commits, tags, remote refs or GitHub releases are created. Logs are sanitized using
the same guard as real validation. No registries or notifications are involved.
Generated real release notes
use the [path-based classification policy](../../.github/RELEASE_NOTES.md).

## Workflow stages and public verification

New releases and dry runs are supported through GitHub Actions only. Dispatch
**Release** or **Release dry run** from `main` and use the workflow inputs to select
a version. Tests always run for both workflows.

`lifecycle.py` exposes the internal stages used by the workflow actions:
`plan`, `materialize`, `recheck`, `preview`, `prepare`, `verify` and `publish`. Each stage
accepts only its own arguments and requires explicit plan or recovery paths.
The plan stage takes an explicit baseline and optional version override; the
preparation action reconstructs and checks the validated tree before signing.
The real workflow gates signed preparation and publication on protected environment approval.

Public verification remains available without a publisher account or secrets:

```sh
python3 scripts/release/signing.py verify-tag vX.Y.Z
python3 scripts/release/signing.py verify-commit COMMIT
python3 scripts/release/lifecycle.py verify --output /path/to/recovery
```

## Signing certificate and isolation

The public certificate in `publisher.asc` is safe to commit and is registered on
`scylladb-publisher`. Obtain it from a reviewed repository revision and confirm
its fingerprint through a trusted channel. Consumer verification must require the
pinned signing fingerprint for every signature; importing this certificate into a
keyring alone does not constrain which key GnuPG accepts. The README uses an
isolated temporary keyring, disables automatic key retrieval/import and checks
each successful `VALIDSIG` record against the signing fingerprint below.

- Certification fingerprint: `04E63A9B9DC6BCE2BA182CBFB1F1949F8B9A0FC6`.
- Signing fingerprint: `15F46DE2ED437CB62E4C6F4BBA5DD9E6771F70D5`.
- Identity: `ScyllaDB Publisher (scylladb/alternator-client-cpp) <publish.code@scylladb.com>`.
- Expiration: `2028-10-19T15:45:24+00:00`.

Signing secrets belong only in the protected `release` environment:
`GPG_PRIVATE_KEY` (ASCII-armored protected signing-subkey export) and
`GPG_PASSPHRASE` (single-line passphrase). Keep the primary private key offline.
Actions operators may be approved maintainers other than the publisher account;
signatures always use the pinned repository subkey and publisher identity.
Every production-signing or publication job must declare `environment: release`.

Each signing stage uses a scoped `signing_session` or `signing.py exec` session. The session imports
only the protected signing subkey, checks that primary private material is absent,
and verifies a fresh-agent signing preflight against the pinned public certificate.
Anonymous pipes supply the key export and passphrase; the helper does not stage
either input in a temporary file or command-line argument. Imported keys stay in
the temporary keyring. These pipes protect delivery to GnuPG; wrapped commands
and their descendants inherit `RELEASE_GPG_PASSPHRASE` or
`RELEASE_GPG_PASSPHRASE_FILE` and can read the passphrase or its file. Treat all
commands run through `signing.py exec` as trusted recipients of those inputs.
Git configuration applies only to the command and its children, including cloned
checkouts. Existing runtime Git settings are preserved.
Recursive Make cannot restore the consumed private-key inputs from command-line
overrides. Temporary keyrings are removed on success, failure, or catchable
cancellation, without changing checkout configuration or writing state to
`GITHUB_ENV`. Guarded commands require Linux with `/proc`. The guard temporarily
acts as a child subreaper, tracks descendants across new process sessions and
double forks, and stops/reaps them before keyring cleanup. It preserves existing
children and restores the caller's original subreaper setting. If ownership cannot
be established, it refuses to start the command.
Runner cleanup is still needed after an uncatchable kill or machine failure.

The low-level signing helper does not impose release-account policy. Wrapped
commands have no overall time limit; each GPG operation has its own timeout and
reads the current passphrase, so long checks do not depend on an agent cache.
A failed command propagates its exit status and still cleans up the session.
Agent-shutdown failures produce a fixed warning without replacing that status.
Helper failures report a fixed operation label and exit status or error category,
without including command arguments, captured output, or exception payloads.
Wrapped commands run through `guard.py`: stdout and stderr are captured separately
in bounded memory (8 MiB combined), then sanitized before either stream is printed
or saved. Known credential values, input-file paths, keyring/wrapper paths, and
their base64, hexadecimal, URL, JSON, XML and shell-escaped forms are redacted.
This includes double URL encoding, case-insensitive percent escapes, and encoded
username/password pairs. Authorization headers and credential assignments are
masked even when their values were not supplied to the helper. Overlapping
matches are combined against the original bytes before inserting redaction markers. Raw
command output is never spooled to disk. Set `RELEASE_LOG_DIR` to save sanitized
`stdout.log` and `stderr.log`, including after command failure or cancellation.
Overflow or incomplete capture withholds the streams and fails a successful
command. Log-write failures also fail success, while preserving a command's
nonzero status or cancellation. Credential-bearing argv, shell tracing and common
debug/trace modes are rejected before private-key import. Guard errors disclose
only fixed diagnostics.

The guard is not a sandbox or a defense against deliberately transformed or
exfiltrated credentials. Commands still receive the passphrase inputs and must be
trusted. Do not print credentials, dump the environment, or enable tracing.
Run `make test-release-signing` to exercise signing with disposable keys.

Direct artifact signing uses the same isolated session and credential inputs:

```sh
python3 scripts/release/signing.py sign-files package.tar.gz SHA256SUMS
```

Signatures use `FILE.asc` beside the supplied artifact path, including when that
path is a symlink. Existing signatures are verified and reused without overwriting
them. If every signature already exists, verification requires only public material.
When using the Python API inside an existing session, pass its environment explicitly as
`sign_files(files, signing_env)`.

Consumers should obtain this public certificate from this repository at a reviewed
commit, check the certification fingerprint above through a trusted channel, and
follow the [source-release verification instructions](../../README.md#source-releases).
That procedure uses an isolated keyring, disables automatic key retrieval and
requires the pinned signing fingerprint.

Require one `GOODSIG` with the signing subkey's final 16 fingerprint characters
and one `VALIDSIG` with the full signing and primary fingerprints above.
Reject `BADSIG`, `ERRSIG`, `EXPSIG`,
`EXPKEYSIG`, `REVKEYSIG`, `KEYREVOKED`, `KEYEXPIRED`, and `SIGEXPIRED` status records,
as well as `FAILURE` and `ERROR`, even when `VALIDSIG` is also present.
`git verify-tag --raw TAG` and
`git verify-commit --raw COMMIT` provide the equivalent check for Git objects.
Keyserver presence alone establishes neither trust nor the expected repository
identity.

Rotate by preparing a new independent certificate, validating its protected subkey,
registering its public certificate on the publisher account, publishing the public
certificate, reviewing fingerprint/public-certificate updates together, and updating
the secret pair in a coordinated release pause. Keep old public certificates available
for historical releases. Never revoke the previous key merely to rotate it. If a key
is compromised, stop releases and use the offline revocation certificate; fix the
exposure before resuming. Do not rerun publication after a partial release without
following the repository's recovery instructions.

## Deployment protection and rollout

Configure the protected `release` environment in GitHub with the required
reviewers, allowed deployment branches and both signing secrets. Only `main`
launches a release; production signing and publication share one environment
approval. Environment settings are administered in GitHub, without an additional
API readiness check or a hard-coded reviewer identity in the release tooling.

Keep the existing immutable `v*` tag ruleset active: tag updates and deletion are
forbidden with no bypass actors. Enable repository release immutability before
the first release. The workflow token must be allowed to push the development
commit to `main` and create new release tags under repository rules. The workflow
does not change protections, grant bypasses or require an App-only creation rule.
It checks the published release's immutable status and stops for manual inspection
if that confirmation fails.

Before the first release, dispatch **Release dry run** from `main` with an explicit
version when no stable root tag exists. Inspect the candidate plan, archives,
checksums, successful test evidence and sanitized logs. Confirm remote refs and
releases are unchanged. Record the run URL; production signing is exercised only
by the protected real release job. An open issue or PR labelled `release-blocker`
continues to prevent real publication.

Release actors and reviewed launch revisions remain trusted. Review changes to
workflow code and keep repository access restrictions in place. Release
immutability protects published tags and assets; it does not replace approval.

## Recovery from partial publication

Stop concurrent release runs and preserve the Actions run URL and recovery
artifact. **Do not rerun the entire workflow after any remote change.** Never
recreate, re-sign, move, delete or force-push a published tag; never overwrite an
asset. A timeout is an unknown outcome until GitHub and Git are inspected.

First verify the manifest signature with a trusted copy of `publisher.asc`, then
verify every hash in `manifest.json`. Import the exact objects into a fresh local
repository, without regenerating commits or signatures:

```sh
git init recovery-work
cd recovery-work
git fetch /absolute/path/to/history.bundle \
  refs/release/development:refs/release/development \
  refs/tags/vX.Y.Z:refs/tags/vX.Y.Z
python3 /path/to/reviewed/scripts/release/lifecycle.py verify \
  --output /absolute/path/to/recovery-artifact
```

Compare `manifest.json` with `git ls-remote` and inspect **all** GitHub releases,
including drafts (`gh api --paginate repos/scylladb/alternator-client-cpp/releases`).
API errors never establish absence. Recheck open issue/PR blockers and repository
protections before any manual publication. Retain the original six files unchanged.

- If preparation or artifact upload failed before the push, no remote refs should
  have changed. Confirm that before abandoning local prepared state and starting
  a fresh validation. A failed dry run should always leave remote state unchanged.
- If atomic push was rejected, confirm neither remote ref changed. If `main`
  advanced, discard the unpushed preparation and validate the new baseline.
- If push succeeded but no draft exists, confirm the remote tag object equals
  `tag_object` and remote main is the retained development commit (or investigate
  later work), then manually create the draft for that **existing** tag with
  generated notes and `--verify-tag`.
- If draft creation timed out, find the existing draft before taking another action.
  If uploads failed, download and hash-check assets already present. Upload only
  missing assets from the retained recovery set, without `--clobber`. Any mismatch
  requires investigation. Verify all six names, sizes, SHA-256 digests and detached
  signatures before publishing the existing draft.
- Immediately before publishing, recheck issue/PR blockers and the exact remote
  tag. Publish only the verified draft. If publication timed out, inspect its
  `draft` and `immutable` fields and its assets. If it is published with the exact
  retained assets, treat publication as complete. Never use a new workflow run to
  finish it. A conflicting published release needs maintainer investigation.

If the recovery artifact is unavailable, do not recreate a signed object under
an existing release tag. Escalate to maintainers with the surviving Git/API evidence.
