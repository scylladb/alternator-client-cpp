# Release notes

The Release publication workflow generates GitHub notes with the existing breaking-change,
feature, documentation, bug-fix and other-change categories. Only the managed
`omit-from-release-notes` label excludes a PR. Generic `cicd` labels and author
identity never exclude changes.

The Classify release notes workflow supports automated and manual classification.
It runs on PR open, push, reopen, edit and close, and accepts a manual
`pull_request` number for backfilling merged PRs. Trusted default-branch code and
configuration run under `pull_request_target`; PR code is never executed.

[labeler.yml](labeler.yml) defines the single union of support paths. Every file
must match: docs, tests, the root README, third-party notices, signing documentation,
the named release-tool tests, every `.github/**` path and development configuration
qualify. This includes release configuration and publication workflows: changes
confined to those paths can be omitted from generated notes. Runtime sources,
headers, CMake files, VERSION, Makefile, release tooling, unknown paths and mixed
changes stay visible. Previous rename paths must qualify
too, so moving runtime source into a test directory cannot hide its removal.

The guard verifies PR identity, complete paginated file metadata, stable head/base
revisions, snapshot hash and actual label. Failures attempt label cleanup and fail
visibly. Label synchronization removes obsolete exclusions; per-PR concurrency
serializes automatic and manual runs. Cleanup remains best effort during API
outages. Maintainers must review relevant merged PR classifications before release;
publication does not wait for this asynchronous classifier.

Backfill with `gh workflow run label-release-notes.yml --ref main -f pull_request=123`.
Confirm the run succeeded for the intended PR revision and verify the actual label.
Run `make test-release-notes` locally with Node.js 22+ and npm.
