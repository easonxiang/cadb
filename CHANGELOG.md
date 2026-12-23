# Changelog

All notable changes to cadb are documented here. cadb is pre-1.0: the
public API is not frozen yet (see
[docs/api-stability.md](docs/api-stability.md)).

## 0.5.0 (unreleased)

Development on `main` toward `0.5.0` (no `v0.5.0` tag or GitHub
Release exists yet). Changes since v0.4.1:

- Apps: structured app task APIs `cadb_task_launch_app`,
  `cadb_task_force_stop_app`, `cadb_task_clear_app_cache`, and
  `cadb_task_clear_app_data` (#73). `clear_data` enforces the same
  system-app protection as `uninstall`/`disable` (`allow_system_apps`
  opt-in); `clear_cache` returns `CADB_ERR_NOT_SUPPORTED` when the
  device lacks `pm clear --cache-only`.
- Metrics: `cadb_task_query_metrics_v1` and `cadb_device_metrics_v1_t`
  for structured CPU, memory, network, `/data` storage, battery,
  uptime, and build ID queries in a single shell v2 roundtrip (#74).
- Mirroring: `cadb_mirror_read_header` and `cadb_mirror_read_frame`
  stream helpers (#75); wire frame format specification is pending.
- Docs: Maven Central usage and badge (#72); documentation alignment
  for v0.4.1 release and 0.5.0 development APIs (C-only for #73–#75,
  bindings pending).

## 0.4.1 (2026-12-21)

Published release with `v0.4.1` tag, prebuilt archives, `.deb`
packages, and Maven Central `com.weenas:cadb-android:0.4.1`. See the
[v0.4.1 release](https://github.com/weenas/cadb/releases/tag/v0.4.1)
for details.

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
