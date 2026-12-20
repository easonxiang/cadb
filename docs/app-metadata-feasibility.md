# Installed app names and icons: feasibility findings

**Status:** Name/icon feasibility plus version/storage-statistics validation;
cross-device coverage remains incomplete.

## Findings

On one Sony BRAVIA Android TV running Android 12 (API 31), installed
application labels and icons could be read from their actual installed APK
resources without installing or starting those applications, and without
pulling APK files to the host. A short-lived Android `app_process` helper used
the framework's `AssetManager` to load the base APK and all paths returned by
`pm path`, parse the compiled manifest, resolve the label/icon resource and
render the drawable as PNG. The helper obtained `zh-CN` from the device default
locale APIs. Chinese and English labels were both observed in the same result
set, as expected for the installed resource selected under that locale.

This proves a feasible path on the tested device. It **does not establish a
stable cross-version/OEM interface**: the approach relies on hidden
`AssetManager` entry points and has only been exercised on Android 12/API 31.
The attempt to access PackageManager through an `ActivityThread`-based helper
was killed by the TV runtime, so this report does not recommend that approach.

## Device and sample results

| Check | Result |
| --- | --- |
| Device | Sony BRAVIA Android TV |
| Android version | Android 12, API 31 |
| Device default locale | `zh-CN` |
| User-app sample | 32 packages; 32 labels and 32 PNG icons returned |
| PNG output | 96 x 96; largest observed sample was 12,609 bytes |
| Icon types in system-package sample | VectorDrawable, AdaptiveIconDrawable, BitmapDrawable, and missing drawable fields observed |
| Split APK case | YouTube TV base APK plus `split_config.armeabi_v7a.apk` loaded together; label `YouTube`, PNG 96 x 96 / 1,181 bytes |
| Missing fields | Some system services/overlays had no usable app label or icon; other package results remained available |
| Device-side temporary helper | Removed after success and failure paths; absence verified |

The sample includes multiple drawable classes, including vector and adaptive
icons. It does not prove that every adaptive icon, OEM resource layout, or split
configuration will decode correctly.

## Package version and storage statistics validation

The metadata helper obtains `PackageInfo.versionName` and
`ApplicationInfo.storageUuid` from PackageManager, then calls the public
`StorageStatsManager.queryStatsForPackage` method for user 0. Since
`app_process` has no application context, it creates a minimal shell operation
context and uses the existing system service. The API call was tested without
granting permissions, changing app-ops, or changing device settings. It
returned the real PackageManager version name and package counters on both
connected TVs:

| Device | Android / API | Package | versionName | app bytes | data bytes | cache bytes |
| --- | --- | --- | --- | ---: | ---: | ---: |
| Sony BRAVIA 4K VH22 | 12 / 31 | `com.google.android.youtube.tv` | `4.40.303` | 64,614,400 | 1,409,024 | 364,544 |
| Google TV Streamer | 14 / 34 | `com.google.android.youtube.tv` | `8.02.302` | 85,964,288 | 21,254,144 | 18,268,160 |
| Google TV Streamer | 14 / 34 | `com.netflix.ninja` | `13.2.4` | 98,747,904 | 0 | 0 |

All returned volume UUIDs matched the PackageManager-reported default storage
UUID. Directly passing that UUID string to the hidden binder returned zero data
counters on these devices, while the public API correctly converts the default
UUID and returned the values above. Production therefore goes through the
public query method.

ADB shell UID 2000 successfully queried stats on both devices. This does not
prove other OEM builds grant the same access. `PACKAGE_USAGE_STATS` remains a
system-level permission for ordinary apps, so permission rejection is returned
as `CADB_ERR_PERMISSION_DENIED` and storage availability flags remain clear.
API levels below 26 do not provide `StorageStatsManager`; storage fields are
unavailable there while other metadata can still be returned.

## Batch timing sample

One warm helper run over the available third-party packages measured:

| Device | User apps in batch | APK paths | Helper elapsed |
| --- | ---: | ---: | ---: |
| Sony BRAVIA 4K VH22, Android 12 | 21 (all available user apps) | 22 | 1.88 s |
| Google TV Streamer, Android 14 | 32 | 70 | 2.21 s |

The 32-app call remained in one helper launch and produced a 166 KiB framed
result. These are single-device observations, not latency guarantees; actual
ADB network time, cold-start effects, shared-UID packages, and OEM storage
calculators can increase latency. Call the synchronous task on a worker thread
and use its cancellation token and configured I/O timeout.

## Earlier label/icon-only performance baseline

The following measurements predate version and storage collection; timings are
single-device observations, not guarantees:

| Operation | Observed time |
| --- | ---: |
| Existing CADB app list, warm | about 275 ms |
| Existing CADB app list, first/cold | about 707 ms |
| One shell batch containing 32 `pm path` queries | about 837–846 ms |
| Metadata helper for 32 apps, warm | about 1,876 ms |
| Metadata helper for 32 apps, first run | about 2,275 ms |
| Estimated list + paths + label/icon metadata for 32 apps | about 3 seconds |

Consequently, the current list API should remain fast and unchanged. Metadata
should be exposed as a separate cancellable task (possibly item-by-item) so the
caller can show package names immediately and fill labels/icons as they arrive.
This timing needs repetition across TV models and OS releases before setting a
public latency contract.

## Safety bounds and remaining validation

The implementation validates package-name syntax and restricts device paths
to expected APK locations, including adopted-storage app paths; traversal
segments are rejected. It caps batches at 32 packages, 16 APK paths per
package, labels and version names at 4 KiB each, individual PNGs at 128 KiB,
PNG dimensions at 96 x 96, and aggregate returned metadata at 4 MiB. It encodes
fields with explicit lengths and carries independent availability flags.

These bounds constrain helper inputs and outputs, but **do not impose a hard
limit on Android's internal resource-table parsing or drawable decoder memory**.
Mock tests cover partial and zero-progress transport I/O, timeout, cancellation,
truncated/malformed helper output, callback errors, and cleanup. Real-device
testing exercised successful helper runs and temporary-file removal; the full
CADB C task, timeout, and cancellation have not been validated against a real
TV. Closing a cancelled ADB shell stream has not been confirmed to stop every
OEM's `app_process` immediately. The helper DEX is pushed transiently under
`/data/local/tmp`; APKs are not pulled to the host, and no SYNC pull API is
used.

## Locale and compatibility gaps

- The TV reported `zh-CN` from both `ro.product.locale` and framework locale
  APIs; the helper used the framework default locale.
- The TV locale was not changed, so the locale-change behavior is not yet
  device-verified.
- Version-name and storage behavior was checked on Sony Android 12/API 31 and
  Google TV Streamer Android 14/API 34. Localized label/icon resource loading
  across OEMs and Android versions is not comprehensively validated.
- A split-installed YouTube TV package worked when all `pm path` results were
  loaded. Other split layouts and resource lookup edge cases remain untested.
- Ordinary `pm list packages` output does not provide labels or icon bytes.
  Installed package metadata must be decoded from device-side resources or via
  a future supported Android-side mechanism.

## Remaining validation

The public API, task handling, bounded helper transfer, and mock coverage are
implemented on the downstream-debug branch. Before opening a PR, remaining
device checks include a full CADB C-client run, permission-denial behavior on an
OEM that restricts shell UID 2000, adopted-storage installs, locale changes,
and cancellation/timeout while `app_process` is active. The two connected
devices validate successful version and storage queries only; they do not
represent the full Android TV / Google TV matrix.
