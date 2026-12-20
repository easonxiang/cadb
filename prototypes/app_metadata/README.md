# Installed app metadata helper

`BatchMain.java` is the Android-side helper embedded by the
`cadb_task_query_app_metadata_v2` implementation. It reads labels and icons
from installed APK resources, retrieves version names and storage volume IDs
from PackageManager, and requests per-package storage counters through
`StorageStatsManager`. Version 1 callers use the same helper in basic mode and
do not request version or storage statistics. The helper is deployed to
`/data/local/tmp` only for the duration of a bounded CADB task.

## Tested path

1. Use the existing ADB shell channel to read `pm path <package>` for each
   selected package.
2. Validate the returned package name and APK paths against strict grammars.
3. Send the bounded package/path list to a short-lived `app_process` helper.
4. The helper opens the installed base and split APK resource tables through
   Android's hidden `AssetManager` API, reads the compiled manifest's label and
   icon resource IDs, resolves localized resources using the device's default
   `LocaleList`, and rasterizes the drawable to a 96x96 PNG.
5. Read `PackageInfo.versionName` and `ApplicationInfo.storageUuid` for user 0,
   then call `StorageStatsManager.queryStatsForPackage` for that volume and
   user. Per-field availability is preserved when a query fails.
6. Return a framed, bounded result stream. Per-package failures do not
   invalidate other results.

The APKs are **not pulled to the host** and no APK bytes are copied to a
different location on the TV. No application is installed, launched, enabled,
disabled, or removed. The only TV-side temporary artifact used was the helper
DEX in `/data/local/tmp`; it was removed and its absence verified after runs.

## Prototype limits

- Depends on hidden `AssetManager` constructor and `addAssetPath`; Android does
  not promise these as a stable public API. OEM and Android-version coverage is
  limited to the devices listed in the feasibility report.
- PackageManager lookup and manager construction use hidden framework access
  because `app_process` has no application context. Storage counters are
  requested through the public `StorageStatsManager` method. API 26+ and ADB
  shell permission behavior vary by device.
- Resource parsing and bitmap decoding happen inside Android framework code.
  Output size and dimensions are bounded here, but this probe does not prove a
  hard memory bound for malformed resource tables or decoder internals.
- A field may be absent, reference an unsupported resource, or fail to decode.
  Its availability flag stays clear and other fields/results continue.
- The shell process launch and `pm path` calls add noticeable latency. Metadata
  must be a separate cancellable/background task; it should not delay the
  existing package list.
- Production now embeds this generated DEX in the C library and uses the
  existing SYNC push protocol from memory; no SYNC pull API is added. The
  helper source is compiled into the C header by `tools/embed_dex.py`.
- Hidden `AssetManager` and PackageManager entry points remain compatibility
  risks, and
  framework resource parsing has no proven hard internal-memory bound.
- Do not use this prototype to manage packages. The package name remains the
  sole operation identifier.

See [the feasibility report](../../docs/app-metadata-feasibility.md) for
measured results and [the API contract](../../docs/app-metadata.md) for the
implemented interface and caller ownership rules.
