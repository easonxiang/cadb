# Changelog

All notable changes to cadb are documented here. cadb is pre-1.0: the
public API is not frozen yet (see
[docs/api-stability.md](docs/api-stability.md)).

## 0.4.1 (unreleased)

Release preparation only so far: the version is bumped to 0.4.1 in the
library, CLI, bindings, docs, and website, but no `v0.4.1` tag or
GitHub Release exists yet. The Homebrew formula stays pinned to the
v0.4.0 tarball until the tag is created and its `sha256` is updated
(see [docs/distribution.md](docs/distribution.md)).

Changes since v0.4.0:

- CLI: adb-style device management and an interactive PTY shell
  (#60) — `connect` remembers devices, `devices` lists them (with
  optional subnet scan), `disconnect` forgets them, and a bare
  `shell` opens a PTY session. `cadb --help` now shows the project
  tagline and homepage.
- CLI: fixed default-device selection so commands without `-s` pick
  the single known/online device as documented (#64).
- Tests: expanded CLI device-management and PTY coverage, with a
  CLI coverage gate in CI (#65).
- Docs: README status badges (#66).
- Packaging: Homebrew tap formula prepared for v0.4.0 under
  `packaging/homebrew/` (#67).
- Bindings: official Python binding — a typed, standard-library-only
  `ctypes` wrapper over the libcadb shared library in
  `bindings/python`, with tests and docs (#68). Not yet published to
  PyPI, and a dedicated Python CI job is not wired up yet.

## 0.4.0 (2026-12-21)

First release with prebuilt static/shared archives and Debian
packages for macOS, Linux, and Windows attached to the GitHub
Release, Maven Central publishing for the Kotlin/Android binding
(`com.weenas:cadb-android`), and `SHA256SUMS` covering every
attached archive. See the
[v0.4.0 release](https://github.com/weenas/cadb/releases/tag/v0.4.0)
for details.
