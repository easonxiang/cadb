# Installed app metadata

`cadb_task_query_apps` remains unchanged and keeps its existing structure and
filtering behavior. It continues to return package names and package metadata
available through the shell. Call the separately versioned
`cadb_task_query_app_metadata_v1` API when localized labels and icons are
needed. Use `cadb_task_query_app_metadata_v2` to additionally request version
names and storage statistics. The v1 result layout and callback ABI remain
unchanged; v1 calls do not request extended metadata from Android.

Both APIs accept up to 32 explicit, validated package names and invoke the
result callback once per requested package, in request order. Each provides
the task ID, UTF-8 display name, PNG icon, availability flags, and per-item
`cadb_err_t`. A failed item does not prevent results for other packages. V2
also provides PackageManager `versionName`, storage volume UUID, and storage
counters where available. An unavailable field has a false flag, NULL pointer,
and zero length. An explicitly empty PackageManager version name is available
with length zero. The existing list keyword continues to match package names
only; these APIs do not add label search.

## Ownership, limits, and task behavior

- The package-name pointer is borrowed for the duration of the synchronous
  call. Callback string and PNG pointers are owned by CADB and valid only until
  that callback returns; copy them to retain them.
- The label is UTF-8 in the device's default resource locale, limited to 4 KiB.
- In v2, `version_name_utf8` is the exact non-null `PackageInfo.versionName`
  supplied by Android PackageManager, encoded as UTF-8 and limited to 4 KiB.
  CADB never derives it from `versionCode`.
- Storage statistics are for Android user 0 and the exact storage volume UUID
  reported for that package by
  [`ApplicationInfo.storageUuid`](https://developer.android.com/reference/android/content/pm/ApplicationInfo#storageUuid).
  The UUID string is available independently from the counters. A missing UUID, absent volume,
  unsupported API, permission denial, or package disappearing during the query
  leaves affected fields unavailable and sets `item_result` accordingly.
- `app_bytes`, `data_bytes`, and `cache_bytes` are unsigned 64-bit byte counts
  with independent availability flags. An available zero is a real zero, not
  an unavailable marker. Total app usage is `app_bytes + data_bytes` (check
  overflow); Android's `data_bytes` already includes cache, so do not add
  `cache_bytes` again. This follows Android's
  [`StorageStats`](https://developer.android.com/reference/android/app/usage/StorageStats)
  definitions for `getDataBytes()` and `getCacheBytes()`.
- `PACKAGE_USAGE_STATS` is required to query other packages. The helper runs
  as ADB shell UID 2000 and calls Android's
  [`StorageStatsManager.queryStatsForPackage`](https://developer.android.com/reference/android/app/usage/StorageStatsManager#queryStatsForPackage(java.util.UUID,java.lang.String,android.os.UserHandle))
  for user 0;
  devices that reject that identity return `CADB_ERR_PERMISSION_DENIED` for
  the item and leave storage fields unavailable. CADB does not grant the
  permission or change device settings. Storage statistics require Android
  API 26 or later; other metadata can still be returned on older releases.
- Icons are PNG, rendered at 96 x 96 pixels, at most 128 KiB each. CADB checks
  PNG chunk structure and CRCs before making the field available.
- Combined returned label, version name, volume UUID, and PNG data is capped
  at 4 MiB per call. The helper output buffer has a separate small allowance
  for framing overhead.
- Fields missing on the device, unsupported, over their limits, or invalid are
  returned unavailable. Package names remain usable with the existing
  enable/disable/uninstall calls.
- The call is synchronous. Use a background worker; the existing ADB I/O
  timeout and cancellation token apply. Cancellation returns
  `CADB_ERR_CANCELLED` and sets the task state to `CADB_TASK_CANCELLED`.
- Task updates report helper deployment, metadata reading, cleanup, and final
  result. If remote helper cleanup fails, `out_task->cleanup_result` reports
  that error; successful metadata with failed cleanup returns the cleanup
  error. `out_task` is required.
- The runner must be configured with ADB and SYNC handles bound to the same
  `cadb_t` session.
  CADB transfers a fixed, embedded helper DEX with bounded SYNC push, runs it
  under `app_process`, and removes its unique file under `/data/local/tmp`.
  No APK is pulled to the host, and target apps are never installed, started,
  or modified.

## Compatibility

The helper reads the installed base and split APK resource tables on-device
with Android `AssetManager`, resolves the compiled manifest's label/icon
resource IDs, applies the system configuration locale, and renders supported
drawables to PNG. It does not use a package-name mapping or network service.

This implementation relies on hidden Android `AssetManager` and
`IPackageManager` entry points to resolve APK resources and retrieve
`PackageInfo`. Storage values come from
`StorageStatsManager.queryStatsForPackage`; because `app_process` has no app
context, the helper creates a minimal context wrapper for the ADB shell
operation package and instantiates the framework manager with its existing
system service. Android does not promise the hidden entry points or that
context-free setup across releases or OEM builds.

The helper was smoke-tested on a Sony BRAVIA running Android 12/API 31 and a
Google TV Streamer. Both allowed the shell helper to query user-0 storage stats
without changing permissions or settings. Tested YouTube TV, VLC, Netflix, and
Kodi samples returned PackageManager version names, storage UUIDs, and
counters. The Sony and Streamer default locales were `zh-CN` and `zh-Hans-CN`.
These spot checks do not establish compatibility across Android releases,
OEMs, removable/adopted storage, or locale changes. The helper source and
feasibility results are in `prototypes/app_metadata/` and
`docs/app-metadata-feasibility.md`.

The helper is built for Android API 19 and later, but this is a build target,
not a claim that all such releases or OEMs have been validated. Run the device
matrix checks before relying on a specific TV model.

The helper DEX was smoke-tested on both devices against installed applications;
temporary DEX files were removed and their absence verified. The end-to-end
CADB C task was verified with the mock ADB/SYNC test suite, not with a
real-device CADB C client.

## Example

```c
static cadb_err_t on_app_metadata(
    void *context, const cadb_app_metadata_v2_t *item)
{
    (void)context;
    if (item->display_name_available) {
        /* Copy item->display_name_utf8 before returning if it must be retained. */
    }
    if (item->version_name_available) {
        /* Preserve the original, possibly empty PackageManager versionName. */
    }
    if (item->app_bytes_available && item->data_bytes_available) {
        /* Total = app_bytes + data_bytes; cache_bytes is already included. */
    }
    if (item->icon_available) {
        /* Copy item->icon_png before returning if it must be retained. */
    }
    return CADB_OK;
}

const char *packages[] = {"com.example.tv"};
cadb_app_metadata_query_v2_t query = {
    packages, 1u, on_app_metadata, NULL
};
cadb_task_info_t task;
cadb_err_t err = cadb_task_query_app_metadata_v2(
    runner, &query, cancel, &task);
```

The task runner's `sync` handle must be non-NULL for this API. Call the
existing `cadb_task_query_apps` separately to get the current package list;
this keeps its normal listing latency and ABI unchanged.

Regenerate the embedded helper after changing its Java source with
`ANDROID_SDK_ROOT=/path/to/android-sdk tools/build_app_metadata_helper.sh`.
The script uses Android platform API 35 and build tools 36.0.0 by default; set
`ANDROID_API` and `ANDROID_BUILD_TOOLS` to override those tool versions.
