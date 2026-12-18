# Releasing the C++ Alternator client

Follow the [release workflow guide](scripts/release/README.md) for configuration,
validation, publication and recovery.

Prepare a single-commit `release/X.Y.Z` PR against current `main` that changes
only `VERSION`. Wait for **Release PR validation**, obtain approval, then
rebase-merge it. The native merge queue is optional.

Publication starts after the PR merges. It verifies the successful validation
and exact landed tree, creates a publisher-signed replacement commit with the
landed commit's original parent, and publishes the signed annotated `vX.Y.Z` tag
and one GitHub release with generated notes and GitHub's source downloads.
`main` keeps its original history. Docs publication is reserved for future work.

Retry failed jobs in the original publication run, or manually dispatch
**Release publication** from `main` with the merged release PR number. Retries
recover the signed commit from an existing verified tag and complete a missing
release without moving published tags. Publication uses the built-in
`GITHUB_TOKEN` and the release environment's two GPG secrets.
