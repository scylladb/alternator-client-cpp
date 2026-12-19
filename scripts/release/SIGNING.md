# Release signing

Follow [the release guide](README.md) for version PRs, validation, GitHub
configuration, publication and recovery. Production signing uses trusted
default-branch helpers after a validated release PR merges. Manual recovery
selects a merged PR number and performs the same source and validation checks.

New releases sign a replacement commit with the landed metadata commit's
original parent and exact tree. The signed annotated tag publishes that commit
without changing `main`. GitHub must verify both signatures and publisher identity.
Retries recover the signed commit from an existing remote tag. GitHub supplies
the source downloads; publication uploads no archives or detached signatures.

## Signing certificate and isolation

The public certificate in `publisher.asc` is safe to commit and is registered on
`scylladb-publisher`. Obtain it from a reviewed repository revision and confirm
its fingerprint through a trusted channel. Consumer verification must require the
pinned signing fingerprint for every signature; importing this certificate into a
keyring alone does not constrain which key GnuPG accepts. The public verification helper uses an isolated temporary keyring, disables
automatic key retrieval and checks each successful `VALIDSIG` record against
the signing fingerprint below.

- Certification fingerprint: `04E63A9B9DC6BCE2BA182CBFB1F1949F8B9A0FC6`.
- Signing fingerprint: `15F46DE2ED437CB62E4C6F4BBA5DD9E6771F70D5`.
- Identity: `ScyllaDB Publisher (scylladb/alternator-client-cpp) <publish.code@scylladb.com>`.
- Expiration: `2028-10-19T15:45:24+00:00`.

Signing secrets belong only in the protected `release` environment:
`GPG_PRIVATE_KEY` (ASCII-armored protected signing-subkey export) and
`GPG_PASSPHRASE` (single-line passphrase). Keep the primary private key offline.
Actions operators may be approved maintainers other than the publisher account;
signatures always use the pinned repository subkey and publisher identity.
The publication job declares `environment: release`. The built-in `GITHUB_TOKEN`
pushes the tag and creates the release; no separate publisher token is needed.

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
The verification helper uses an isolated keyring, disables automatic key retrieval
and requires the pinned signing fingerprint for the Git commit and tag.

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
