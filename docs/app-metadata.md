# Installed app display names and icons

`cadb_task_query_apps` remains unchanged and keeps its existing structure and
filtering behavior. It continues to return package names and package metadata
available through the shell. Call the separately versioned
`cadb_task_query_app_metadata_v1` API when localized labels and icons are
needed.

The v1 API accepts up to 32 explicit, validated package names. It invokes the
result callback once per requested package, in request order. Each callback
contains the task ID, UTF-8 display name and PNG icon where available, plus
independent availability flags and a per-item `cadb_err_t`. An unavailable
field has a false flag, NULL pointer, and zero length. A failed item does not
prevent results for the other packages. The existing list keyword continues
to match package names only; this API does not add label search.

## Ownership, limits, and task behavior

- The package-name pointer is borrowed for the duration of the synchronous
  call. The callback's display-name and PNG pointers are owned by CADB and
  valid only until that callback returns; copy them to retain them.
- The label is UTF-8 in the device's default resource locale, limited to 4 KiB.
- Icons are PNG, rendered at 96 x 96 pixels, at most 128 KiB each. CADB checks
  PNG chunk structure and CRCs before making the field available.
- Combined returned label and PNG data is capped at 4 MiB per call. The helper
  output buffer has a separate small allowance for framing overhead.
- Labels/icons missing on the device, unsupported, over their limits, or
  invalid are returned unavailable. Package names remain usable with the
  existing enable/disable/uninstall calls.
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

This implementation relies on hidden Android `AssetManager` entry points.
Android does not promise those entry points across releases or OEM builds.
The implementation was exercised on one Sony BRAVIA running Android 12/API
31, including a split-installed YouTube TV package, vector/adaptive/bitmap
system-package resources, and missing fields. Other Android/Google TV versions,
OEMs, and locale changes still require device validation. `CADB_ERR_PROTOCOL`
or unavailable per-item fields may result when a device rejects the helper or
cannot resolve a resource. The helper source and feasibility results are in
`prototypes/app_metadata/` and `docs/app-metadata-feasibility.md`.

The helper is built for Android API 19 and later, but this is a build target,
not a claim that all such releases or OEMs have been validated. Run the device
matrix checks before relying on a specific TV model.

The final embedded helper DEX was smoke-tested on the Sony device against
YouTube TV's base APK and `split_config.armeabi_v7a.apk`: it returned `YouTube`
and a 96 x 96, 1,181-byte PNG under locale `zh-CN`; the temporary DEX was
removed and absence verified. The end-to-end CADB C task was verified with the
mock ADB/SYNC test suite, not with a real-device CADB client.

## Example

```c
static cadb_err_t on_app_metadata(
    void *context, const cadb_app_metadata_v1_t *item)
{
    (void)context;
    if (item->display_name_available) {
        /* Copy item->display_name_utf8 before returning if it must be retained. */
    }
    if (item->icon_available) {
        /* Copy item->icon_png before returning if it must be retained. */
    }
    return CADB_OK;
}

const char *packages[] = {"com.example.tv"};
cadb_app_metadata_query_v1_t query = {
    packages, 1u, on_app_metadata, NULL
};
cadb_task_info_t task;
cadb_err_t err = cadb_task_query_app_metadata_v1(
    runner, &query, cancel, &task);
```

The task runner's `sync` handle must be non-NULL for this API. Call the
existing `cadb_task_query_apps` separately to get the current package list;
this keeps its normal listing latency and ABI unchanged.

Regenerate the embedded helper after changing its Java source with
`ANDROID_SDK_ROOT=/path/to/android-sdk tools/build_app_metadata_helper.sh`.
The script uses Android platform API 35 and build tools 36.0.0 by default; set
`ANDROID_API` and `ANDROID_BUILD_TOOLS` to override those tool versions.
