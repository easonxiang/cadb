# libcadb API documentation {#mainpage}

**libcadb** is a lightweight, dependency-free C11 library that connects
directly to Android devices over ADB TCP — without bundling the `adb`
executable or running a host ADB server.

Start with the [integration guide](integration.md) for CMake, pkg-config,
Swift Package Manager, Maven, and manual FFI consumption, then browse the
public headers:

- `<cadb/cadb.h>` — umbrella header
- `<cadb/adb.h>` — session, streams, shell, exec
- `<cadb/sync.h>` — SYNC push/pull/stat/list/remove
- `<cadb/transfer.h>` — tar-streaming directory transfer, SYNC fallback, resumable files
- `<cadb/task.h>` / `<cadb/apps.h>` — APK and split-APK install, app management tasks
- `<cadb/discovery.h>` — IPv4 range TCP probing
- `<cadb/forward.h>` — TCP streams and single-connection port forwarding
- `<cadb/net.h>` — pluggable transport (POSIX/Winsock built in)
- `<cadb/pairing.h>` — optional wireless-debugging pairing protocol layer
- `<cadb/types.h>`, `<cadb/version.h>`, `<cadb/export.h>`

The same core also ships as the single-binary `cadb` command line tool
(connect, shell, exec, push/pull/stat/list, APK and split-APK install,
TCP port forwarding); see [cli.md](cli.md).

Versioning and compatibility rules are in
[api-stability.md](api-stability.md). The exact exported symbol surface is
listed in `api-symbols.txt` / `api-symbols-pairing.txt` and enforced by CI.
