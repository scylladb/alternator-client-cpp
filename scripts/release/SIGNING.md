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
Real releases check the live deployment environment before validation, before
opening the signing session, immediately before the atomic push, and immediately
before publishing the draft. A policy mismatch or unreadable response stops the
release. The read-only workflow token has Actions read permission for these
queries; the publishing App retains its existing three permissions.

Validation preserves launch-revision helpers before selecting source. It constructs
an unsigned release tree whose only change is `VERSION=X.Y.Z`, runs checks in an
isolated worktree, and records the baseline commit, selected version and tree ID.
Open issues **and pull requests** labelled `release-blocker` stop real releases
before validation, after validation, after approval, before the atomic push and
immediately before publishing the draft. Pagination and API errors fail closed.
Dry runs skip blocker checks.

After approval, a fresh runner reconstructs that same tree.
Only trusted launch helpers run in the credentialed job; no source build commands,
selected-source hooks, executables or caches run there. Preparation creates:

1. A signed commit containing `VERSION=X.Y.Z`, directly on the recorded baseline.
2. A signed annotated `vX.Y.Z` tag on the release commit.
3. A signed development commit containing `X.Y.(Z+1)-SNAPSHOT`, directly on the
   release commit.

Public-key-only verification independently checks both signatures, the exact parent
chain, the tag object/name/target and both complete version-only trees. Source
archives are generated from the release commit with a common
`alternator-client-cpp-X.Y.Z/` root. Exactly six public assets are published:

- `alternator-client-cpp-X.Y.Z.tar.gz` and its `.asc` signature.
- `alternator-client-cpp-X.Y.Z.zip` and its `.asc` signature.
- `SHA256SUMS` and its `.asc` signature.

The archives contain tracked source, build files, documentation and licenses.
They contain no compiled binaries. Before any remote changes, Actions must retain
`release-recovery-VERSION-RUN-ATTEMPT`: `history.bundle` (the exact signed Git
objects), those six assets, and `manifest.json` plus its detached signature. The
signed manifest identifies the baseline, release/development commits, tree, tag
object and SHA-256 hashes of the bundle and all assets. Artifacts expire after
seven days; download recovery evidence promptly and keep it until publication
is reconciled.

Real publication rechecks blockers, unused version and remote `main`, then pushes
the development commit and tag together with `git push --atomic`, without force.
It creates a new GitHub **draft** with generated notes, uploads all six assets,
checks names, states, sizes and server SHA-256 digests, rechecks blockers and refs,
and publishes the draft. It requires immutable publication. This follows
[GitHub's draft-first release sequence](https://docs.github.com/en/repositories/releasing-projects-on-github/managing-releases-in-a-repository).
Dry runs package the validated unsigned tree as `.tar.gz` and `.zip`, verify
the complete tracked contents and `VERSION`, and retain both archives,
`SHA256SUMS`, `plan.json` and `SUMMARY.md` as `release-preview-ATTEMPT`.
No signing session, commits, tags, remote refs or GitHub releases are created.
Preview logs are sanitized using the same guard as real validation. No registries,
Sonatype credentials or notifications are involved. Generated real release notes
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

## Release App and tag creation policy

A dedicated organization-owned GitHub App publishes real releases. Install it on
this repository only, with **Contents: write**, **Issues: read** and
**Pull requests: read**. Keep **Administration** unset: the publisher must not be
able to modify the tag policies. Store its private key as
`RELEASE_APP_PRIVATE_KEY` in the protected `release` environment. Set the
`RELEASE_APP_ID` environment variable in GitHub's environment **Variables** to the
App's numeric **App ID**, not its installation ID or client ID. Retain the existing
GPG signing secrets; the GitHub App identity authenticates publication and does
not replace the pinned OpenPGP signing identity.

After environment approval, the real workflow creates a short-lived installation
token scoped to this repository and those three permissions. Checkout uses that
token for the atomic Git push, and release API calls use the same identity.
`GITHUB_TOKEN` remains read-only. Dry runs use no App credentials. The token action
revokes its token at job completion.

Repository administrators must install a **second, creation-only** ruleset before
the first real release. Keep `Immutable release tags` (ruleset `25740501`) active
and unchanged: it prevents updates and deletion of every `v*` tag, with **no
bypass actors**, including the release App. The new creation ruleset must be
active for `refs/tags/v*`, have no exclusions, contain only the `creation` rule,
and grant `always` bypass only to the configured App. Do not add administrator,
maintainer, team, user, deploy-key or other App bypasses. Keeping the policies
separate prevents a creation bypass from permitting tag replacement or deletion.

Generate and inspect the creation policy locally, substituting the App ID:

```sh
python3 scripts/release/tag_rules.py generate --app-id 123456 > release-tag-creation.json
```

An administrator then installs that reviewed JSON using the repository's ruleset
settings, or the following explicit administration command. This changes remote
settings; neither the generator nor the release workflow runs it automatically.

```sh
gh api --method POST repos/scylladb/alternator-client-cpp/rulesets \
    --input release-tag-creation.json
python3 scripts/release/tag_rules.py check \
    --repo scylladb/alternator-client-cpp --app-id 123456
```

Run the check with administrator credentials that can read the full ruleset
configuration. [GitHub omits bypass actors without ruleset-write access](https://docs.github.com/en/rest/repos/rules#get-a-repository-ruleset);
an omitted actor list fails this administrator check. It prints the verified
`creation` and `immutable` IDs. Save them as protected `release` environment
variables `RELEASE_TAG_CREATION_RULESET_ID` and
`RELEASE_TAG_IMMUTABLE_RULESET_ID`, respectively. Re-run the full administrator
check after every policy or App change. Record the reviewed configuration and
readback with the release rollout evidence.

The real workflow checks the pinned rulesets after approval, immediately before
the atomic push, and immediately before draft publication. It requires active,
separate creation and update/deletion rules covering every `v*` tag without
exclusions. Missing IDs, policies, or API responses stop publication. These
runtime checks deliberately use `--metadata-only`: the publishing token cannot
see hidden bypass actors and cannot establish that their configuration has not
drifted. Visible bypass lists, when returned, must still match the full policy.
Administrator readback remains a prerequisite; do not grant the publisher
Administration permissions just to expose actor lists. GitHub enforces the actual
rules at push time, so direct tag creation by ordinary maintainers and
`GITHUB_TOKEN` is rejected once the creation policy is installed correctly.

Before closing the release-blocker issue, complete App/secret/variable setup,
install and read back both policies, and record a successful unsigned dry run.
Verify denial of direct maintainer tag creation in a disposable test repository
with the same policies; do not use a production version tag as a probe. Merging
this code does not install repository settings or prove those rollout steps.

For emergency publication, use the protected release workflow with its blocker
checks. If the App is unavailable, stop and repair the App installation or rotate
its protected key. If exceptional manual recovery is necessary, administrators
must explicitly authorize and audit a temporary **creation-only** policy change,
recheck blockers, and restore and read back the policy immediately afterward.
Never relax the separate update/deletion policy or recreate an existing tag.

## Deployment protection and rollout

The `release` environment must allow branch `main` only, require approval from
`scylladb/drivers`, allow self-review, disable administrator bypass and hold both
signing secrets. Keep the existing immutable `v*` tag ruleset active: tag update
and deletion are forbidden with no bypass actors. Enable repository release
immutability before the first release. YAML cannot establish these settings.
Environment ref rules apply to the workflow launch ref.
Checking the repository immutability setting through the API requires
administration read access, which the workflow's `contents: write` token lacks.
Administrators must keep it enabled; the publisher checks the resulting release's
immutable status and stops for manual inspection if that confirmation fails.

Historical settings readback on 2026-11-05: release immutability is
`enabled=true`; deployment branch policy ID `63996649` permits only branch `main`
(the former `v*` deployment policy was removed). Drivers team ID `8797733` remains
the reviewer, `prevent_self_review=false` and `can_admins_bypass=false`. The
separate immutable-tag ruleset ID `25740501` was preserved without modification.

After merge, dispatch **Release dry run** from `main`, download the seven-day
unsigned preview artifact and inspect its plan, archives, checksums and sanitized
logs. Production signing is exercised only by the protected real release job.
Confirm remote refs/releases are unchanged. Record the run URL before the first
real release. Local tests and API readback do not establish that a dry run has
occurred. Do not retire old secret copies until that rehearsal succeeds.

### Read-only readiness checks

Check deployment protections independently of a version or signing credentials:

```sh
python3 scripts/release/readiness.py environment --repo scylladb/alternator-client-cpp
```

This requires Actions read access. It checks the documented reviewer team,
self-review setting, disabled administrator bypass, and the complete deployment
branch-policy listing. Only branch `main` is allowed; tag and wildcard policies
are rejected. Production checks use `RELEASE_READINESS_TOKEN` for these reads
without replacing the App token used for publication. Dry runs remain independent
of the protected environment so they can rehearse before rollout is complete.

After App setup and a successful dry run on current `main`, run the administrator
rollout check with credentials that can read environment variables, secret names,
full tag rules including bypass actors, and Actions history:

```sh
python3 scripts/release/readiness.py rollout --repo scylladb/alternator-client-cpp
```

The check requires repository release immutability, the three protected App/ruleset
variables and all three App/GPG secret names, verifies both pinned ruleset IDs against full administrator readback,
and requires a successful manual Release dry run at current `main`. Paginated
metadata must be complete; API errors, missing metadata and an advancing `main`
fail closed. Both commands only read GitHub configuration and history.

The rollout check reads secret names, never secret values. It cannot establish
that an App private key can mint a token, that signing credentials work, or that
an operator inspected preview artifacts. Keep the App installation check, the
disposable-repository tag-denial test and artifact inspection as manual rollout
steps. Save the readback and dry-run URL with their reviewed commit before closing
the release-blocker issue. Open blocker checks remain separate: readiness success
does not authorize publication while a `release-blocker` issue or PR is open.

Release actors and reviewed launch revisions remain trusted. An authorized actor
who modifies the workflow or runs an old workflow can bypass its internal policy;
keep repository access and external tag restrictions in place. Release immutability
protects published tags and assets; it does not replace review or approval.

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
