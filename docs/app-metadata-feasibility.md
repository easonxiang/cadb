# Installed app names and icons: feasibility findings

**Status:** Phase 1 prototype; not a production feature or API proposal.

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

## Performance sample

Timings are single-device observations, not guarantees:

| Operation | Observed time |
| --- | ---: |
| Existing CADB app list, warm | about 275 ms |
| Existing CADB app list, first/cold | about 707 ms |
| One shell batch containing 32 `pm path` queries | about 837–846 ms |
| Metadata helper for 32 apps, warm | about 1,876 ms |
| Metadata helper for 32 apps, first run | about 2,275 ms |
| Estimated list + paths + metadata for 32 apps | about 3 seconds |

Consequently, the current list API should remain fast and unchanged. Metadata
should be exposed as a separate cancellable task (possibly item-by-item) so the
caller can show package names immediately and fill labels/icons as they arrive.
This timing needs repetition across TV models and OS releases before setting a
public latency contract.

## Prototype safety bounds and open engineering work

The prototype validates package-name syntax and restricts device paths to
expected APK locations; it rejects traversal segments. It caps batches at 32
packages, 16 APK paths per package, labels at 4 KiB, individual PNGs at 128 KiB,
PNG dimensions at 96 x 96, and aggregate metadata at 4 MiB. It encodes fields
with explicit lengths and marks empty label/icon fields unavailable.

These bounds constrain the helper's input and output, but **do not impose a
hard limit on Android's internal resource-table parsing or drawable decoder
memory**. Production design must address that risk, handle cancellation while
the process is active, validate every transport write/read against partial
progress and zero progress, and define reliable helper delivery and cleanup.
The current prototype uses a transient DEX file under `/data/local/tmp`; it
does not yet implement a CADB transport for delivering that DEX. We found no
need for SYNC pull in this path. Any bounded SYNC push should be reviewed as a
separate capability before implementation.

## Locale and compatibility gaps

- The TV reported `zh-CN` from both `ro.product.locale` and framework locale
  APIs; the helper used the framework default locale.
- The TV locale was not changed, so the locale-change behavior is not yet
  device-verified.
- No second Android TV / Google TV model or Android version was available for
  comparison. The API 31 result cannot establish compatibility with older or
  newer releases.
- A split-installed YouTube TV package worked when all `pm path` results were
  loaded. Other split layouts and resource lookup edge cases remain untested.
- Ordinary `pm list packages` output does not provide labels or icon bytes.
  Installed package metadata must be decoded from device-side resources or via
  a future supported Android-side mechanism.

## Recommendation and next gates

Proceed to a separately reviewed API/design phase, not a production
implementation yet. Preserve `cadb_task_query_apps` and its structure layout.
Define a versioned metadata task with explicit per-field availability, bounded
PNG callback/buffer ownership, task ID, standard errors, cancellation, timeout,
and per-item failure semantics. Keep keyword filtering package-name-only.
Metadata should be requested separately from the normal list and bounded by
both per-icon and aggregate limits.

Before production implementation, validate at least one additional TV/Google
TV release and vendor, plus locale switching, ordinary PNG/vector/adaptive
icons, split APKs, corruption, disconnect, timeout, and cancellation. Decide
how the helper is delivered and whether the hidden API dependency is acceptable
for the supported device matrix. If that dependency cannot meet the project's
stability requirements, stop and evaluate a different Android-side mechanism
before adding a public API.

When implementation eventually passes upstream CI and device checks, release
an immutable cadb version first; downstream clients can then update their pinned
dependency without implementing ADB or resource parsing themselves.
