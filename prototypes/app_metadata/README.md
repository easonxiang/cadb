# Installed app metadata feasibility prototype

This directory contains an **experimental Android-side Java probe**, not a
cadb API or production implementation. It was used to test whether installed
APK resources can provide the real application label and icon without
installing or launching the target application.

## Tested path

1. Use the existing ADB shell channel to read `pm path <package>` for each
   selected package.
2. Validate the returned package name and APK paths against strict grammars.
3. Send the bounded package/path list to a short-lived `app_process` helper.
4. The helper opens the installed base and split APK resource tables through
   Android's hidden `AssetManager` API, reads the compiled manifest's label and
   icon resource IDs, resolves localized resources using the device's default
   `LocaleList`, and rasterizes the drawable to a 96x96 PNG.
5. Return a framed, bounded result stream. Per-package failures leave that
   package's fields unavailable; they do not invalidate other results.

The APKs are **not pulled to the host** and no APK bytes are copied to a
different location on the TV. No application is installed, launched, enabled,
disabled, or removed. The only TV-side temporary artifact used was the helper
DEX in `/data/local/tmp`; it was removed and its absence verified after runs.

## Prototype limits

- Depends on hidden `AssetManager` constructor and `addAssetPath`; Android does
  not promise these as a stable public API. OEM and Android-version coverage is
  not established.
- Resource parsing and bitmap decoding happen inside Android framework code.
  Output size and dimensions are bounded here, but this probe does not prove a
  hard memory bound for malformed resource tables or decoder internals.
- A label/icon may be absent, reference an unsupported resource, or fail to
  decode. This prototype reports an empty field in those cases.
- The shell process launch and `pm path` calls add noticeable latency. Metadata
  must be a separate cancellable/background task; it should not delay the
  existing package list.
- Production now embeds this generated DEX in the C library and uses the
  existing SYNC push protocol from memory; no SYNC pull API is added. The
  helper source is compiled into the C header by `tools/embed_dex.py`.
- Hidden `AssetManager` entry points remain the main compatibility risk, and
  framework resource parsing has no proven hard internal-memory bound.
- Do not use this prototype to manage packages. The package name remains the
  sole operation identifier.

See [the feasibility report](../../docs/app-metadata-feasibility.md) for
measured results and [the API contract](../../docs/app-metadata.md) for the
implemented interface and caller ownership rules.
