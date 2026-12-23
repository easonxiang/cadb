# Device metrics and app task semantics {#device_metrics}

This note documents the structured device metrics query (`#74`), the
additional app management tasks (`#73`), and the mirror stream helpers
(`#75`) added on `main` after `v0.4.1`. All seven symbols are currently
**C-only** (Swift, Kotlin, and Python bindings are pending).

## Structured device metrics (`cadb_task_query_metrics_v1`)

Declared in `<cadb/task.h>`:

```c
cadb_device_metrics_v1_t metrics = {0};
metrics.struct_size = sizeof(metrics);
cadb_err_t err = cadb_task_query_metrics_v1(runner, cancel, &metrics, &task);
```

- **Struct sizing**: `out_metrics` may be zero-initialized (`struct_size == 0`)
  or initialized with `struct_size = sizeof(cadb_device_metrics_v1_t)`.
  Passing a non-zero `struct_size < sizeof(cadb_device_metrics_v1_t)` fails
  with `CADB_ERR_INVALID_ARGUMENT`. On valid calls `cadb_task_query_metrics_v1`
  zeroes `*out_metrics` and sets `struct_size = sizeof(*out_metrics)`.
- **Single-roundtrip collection**: queries seven sections over one
  `shell,v2` invocation (`/proc/stat`, `/proc/meminfo`, `/proc/net/dev`,
  `/proc/uptime`, `df -k /data`, `dumpsys battery`, and
  `getprop ro.build.display.id`).
- **Independent availability flags**: each section has an independent
  `*_available` boolean. If a section is missing, empty, or unparseable,
  its `*_available` flag remains `false` without fabricating values:
  - `cpu_available`: `cpu_total_ticks`, `cpu_idle_ticks` (idle + iowait when
    present), `cpu_core_count` (from `/proc/stat`).
  - `mem_available`: `mem_total_kib`, `mem_available_kib` (from
    `MemAvailable:`, falling back to `MemFree:` in `/proc/meminfo`).
  - `net_available`: `net_rx_bytes`, `net_tx_bytes` (summed across non-`lo`
    interfaces in `/proc/net/dev`).
  - `storage_available`: `storage_total_kib`, `storage_available_kib` (from
    `df -k /data`).
  - `battery_available`: `battery_level` (0–100), `battery_status`,
    `battery_ac_powered`, `battery_usb_powered` (from `dumpsys battery`;
    requires `present: true` when `present:` is reported and `level <= 100`).
    Always gate all `battery_*` fields on `battery_available`.
  - `uptime_available`: `uptime_seconds` (from `/proc/uptime`).
  - `build_id_available`: `build_id[128]` (from `getprop ro.build.display.id`,
    non-empty).

## App management tasks (`<cadb/apps.h>`)

In addition to `cadb_task_uninstall_app`, `cadb_task_enable_app`, and
`cadb_task_disable_app`, `<cadb/apps.h>` provides four user-0 tasks:

- `cadb_task_launch_app`: launches the package's launcher activity
  (`monkey -p <pkg> -c android.intent.category.LAUNCHER 1`).
- `cadb_task_force_stop_app`: force-stops the package (`am force-stop --user 0`).
- `cadb_task_clear_app_cache`: clears cached data (`pm clear --cache-only`).
  Returns `CADB_ERR_NOT_SUPPORTED` when the target device does not support
  `--cache-only`.
- `cadb_task_clear_app_data`: clears all application data (`pm clear --user 0`).

### System-app protection semantics

- `cadb_task_uninstall_app`, `cadb_task_disable_app`, and
  `cadb_task_clear_app_data` check `pm list packages --user 0 -s` when
  `request->allow_system_apps` is `false`. System packages are rejected with
  `CADB_ERR_PERMISSION_DENIED`, and incomplete or failed listings fail
  closed (`CADB_ERR_PROTOCOL` / I/O error).
- `cadb_task_enable_app`, `cadb_task_launch_app`,
  `cadb_task_force_stop_app`, and `cadb_task_clear_app_cache` do not run the
  system-package guard.

## Mirror stream helpers (`<cadb/adb.h>`)

- `cadb_mirror_read_header()` and `cadb_mirror_read_frame()` read the
  stream header (`cadb_mirror_header_t`) and individual frames
  (`cadb_mirror_frame_t`) from an open mirror `cadb_stream_t`.
- The wire frame format specification is **pending** (not yet stabilized as
  a public protocol).
