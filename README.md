# cadb

<p align="center">
  <img src="web/branding/cadb-logo-dark.svg" alt="cadb — C11 ADB client library" width="192">
</p>

<p align="center">
  <a href="https://github.com/weenas/cadb/actions/workflows/ci.yml"><img src="https://github.com/weenas/cadb/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/weenas/cadb/releases"><img src="https://img.shields.io/github/v/release/weenas/cadb" alt="Release"></a>
  <a href="https://github.com/weenas/cadb/releases"><img src="https://img.shields.io/github/downloads/weenas/cadb/total" alt="Downloads"></a>
  <a href="https://central.sonatype.com/artifact/com.weenas/cadb-android"><img src="https://img.shields.io/maven-central/v/com.weenas/cadb-android" alt="Maven Central"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/weenas/cadb" alt="License: MIT"></a>
  <img src="https://img.shields.io/badge/C-11-blue" alt="C11">
  <img src="https://img.shields.io/badge/platforms-Linux%20%7C%20macOS%20%7C%20Windows%20%7C%20Android%20%7C%20iOS-lightgrey" alt="Platforms">
  <img src="https://img.shields.io/badge/coverage-83%25%20src%20%2F%2073%25%20cli-brightgreen" alt="Coverage">
  <a href="https://github.com/weenas/cadb/commits/main"><img src="https://img.shields.io/github/last-commit/weenas/cadb" alt="Last commit"></a>
</p>

## Embed ADB directly into your app.

A lightweight, dependency-free C11 library that connects directly to Android devices over ADB TCP — without bundling the `adb` executable or running a host ADB Server.

**Pure C11 · Small native core · C ABI for many languages · Caller-managed keys and TLS · Cancellable device tasks**

The native library itself needs no virtual machine, garbage collector, interpreter, or C++ runtime, keeping a small native footprint that varies by platform, toolchain, and build options.

```mermaid
flowchart LR
    App["Your app<br/>C · Swift · Kotlin/JNI · Flutter · React Native · Rust · Python · C++"]
    Core["cadb<br/>native C11 library"]
    Transport["POSIX / Winsock TCP<br/>or custom transport / TLS"]
    Device["Android / TV<br/>adbd"]
    App -->|"C ABI / FFI / bridge"| Core
    Core --> Transport --> Device
```

### Why embed cadb?

- **No host ADB stack to ship or supervise** — link the C library into your app and connect directly to the device's ADB TCP endpoint.
- **Keep security in your app** — ADB signing is provided through callbacks; TLS can use a platform transport. Private keys and trust policy stay with the host application.
- **Build complete device workflows** — Shell v2, tar-streaming and resumable file/directory transfer with SYNC fallback and stat/list, APK and split APK (install-multiple) install, installed-app queries, app launch/force-stop/clear-cache/clear-data/uninstall/enable/disable, device info and structured metrics (`cadb_task_query_metrics_v1`), key events, text input, mirror stream helpers (`cadb_mirror_read_header` / `cadb_mirror_read_frame`, frame format spec pending), and single-connection TCP port forwarding are available through one C ABI.
- **Own timeouts and cancellation** — network operations accept timeouts and a thread-safe cancellation token; transports are injectable for platform integration and tests.

Use cadb from **C/C++, Swift/Objective-C, Android JNI, Flutter/Dart FFI, React Native native modules, Rust, or Python**. Swift, Kotlin/Android, and Python have official bindings (see below); the other language examples include the required bridge/FFI layer and are integration starting points, not zero-setup bindings.

### Swift (Swift Package Manager)

Add this repository as a package dependency and `import Cadb`. The root
`Package.swift` compiles the C core directly from `src/` (POSIX backend;
the optional cadb-pairing module is not included) and provides a
type-safe async wrapper: connect, shell v2, SYNC push/pull/stat/list/remove,
APK and split-APK install, TCP streams and single-connection port
forwarding, with Swift task cancellation wired to cadb cancellation
tokens. Covers the v0.4.1 session, SYNC, install, and forwarding
surface; newer 0.5.0-dev C APIs (app tasks, `cadb_task_query_metrics_v1`,
and `cadb_mirror_read_header`/`cadb_mirror_read_frame`) are currently
C-only (Swift binding pending). See [bindings/swift/README.md](bindings/swift/README.md).

### Kotlin/Android

The Android library in `bindings/kotlin` builds the same C core into an
AAR via `externalNativeBuild` CMake with a thin JNI shim, and exposes a
coroutines API covering the v0.4.1 surface (connect, shell v2, SYNC
push/pull/stat/list/remove, APK and split-APK install, TCP streams and
single-connection port forwarding). Newer 0.5.0-dev C APIs (app tasks,
`cadb_task_query_metrics_v1`, and
`cadb_mirror_read_header`/`cadb_mirror_read_frame`) are currently
C-only (Kotlin binding pending). It is published to Maven Central
(first release: v0.4.1). With `mavenCentral()` in your repositories:

```kotlin
// build.gradle.kts
dependencies {
    implementation("com.weenas:cadb-android:0.4.1")
}
```

See [bindings/kotlin/README.md](bindings/kotlin/README.md).

### Python

The Python binding in `bindings/python` is a thin, typed `ctypes`
wrapper over the libcadb shared library (standard library only),
covering the v0.4.1 session, shell v2, exec, SYNC
push/pull/stat/list/remove, and APK and split-APK install surface, with
progress handlers and cancellation tokens. TCP forwarding and newer
0.5.0-dev C APIs (app tasks, `cadb_task_query_metrics_v1`, and
`cadb_mirror_read_header`/`cadb_mirror_read_frame`) are currently
C-only (Python binding pending). It is not yet published to
PyPI; install it from a checkout and point `CADB_LIBRARY` at a shared
libcadb build. See [bindings/python/README.md](bindings/python/README.md).

### Command line tool

`cadb` is also a single-binary CLI on top of libcadb -- connect, shell
(including an interactive PTY shell), exec, push/pull/stat/list, APK
and split-APK install, and TCP port forwarding, with no host adb
server. Like `adb`, it remembers connected devices and picks the
single known/online one by default, so `-s` is only needed with
several devices online. See [docs/cli.md](docs/cli.md).

[Project website](https://cadb.weenas.com) · [Browse language samples](examples/languages/README.md) · [Quickstart](#quickstart-samples) · [Build and test](#building--testing)

> **AI coding tools:** Read [AGENTS.md](AGENTS.md) for contribution guidance before making changes. This file points to the project documentation for API and integration details rather than duplicating it.

## Core capabilities

- **Direct ADB/TCP client**: 24-byte packet framing, CNXN negotiation, callback-based AUTH (at most `CADB_MAX_AUTH_ROUNDS` token challenges), optional STLS upgrade, and up to 64 concurrent streams demultiplexed per session.
- **Application-ready shell**: Shell v2 captures stdout/stderr separately and returns the device command's exit status.
- **File and APK workflows**: `cadb_transfer_push/pull` move files and directory trees by streaming a ustar archive through the device `tar` over shell v2 (falling back to recursive SYNC), and single files can transfer resumably via a verified `.cadb-part` staging file (see [docs/transfer.md](docs/transfer.md)); SYNC itself pushes and pulls files in chunks up to 65536 bytes, reports progress, supports cancellation, stats and lists remote paths, and best-effort cleans up failed transfers (remote partial on push, local partial on pull); APK tasks report task-ID-scoped transfer progress (aggregated across splits for install-multiple), install/cleanup stage updates, and cleanup errors.
- **TCP port forwarding**: `cadb_open_tcp_stream()` opens the device `tcp:<port>` service; `cadb_tcp_forward()` bridges one host-accepted local connection to a device port (the `tcpForward(hostPort, targetPort)` equivalent for a single client), honoring ADB flow control, local half-close, cancellation, and byte-count reporting. Listening/accepting stays with the host; concurrent clients may forward over separate streams of the same session from separate threads.
- **Structured device metrics and mirror stream helpers**: `cadb_task_query_metrics_v1()` reads CPU ticks, memory, network counters, `/data` storage, battery, uptime, and build ID in one shell v2 roundtrip with per-section `*_available` flags (see [Device metrics](docs/device-metrics.md)). `cadb_mirror_read_header()` and `cadb_mirror_read_frame()` read mirror stream headers and frames (the wire frame format specification is pending).
- **Portable C API**: Opaque handles and a C ABI designed for C++, Swift/Objective-C, JNI, and FFI callers.
- **Pluggable networking**: Built-in POSIX TCP on macOS/Linux/Android/iOS, built-in Winsock TCP on Windows, or a caller-provided transport for platform sockets, TLS, and deterministic tests.

## What `cadb` Does NOT Do

To keep the library small, auditable, and MIT-pure, `cadb` intentionally excludes:

- **No host-side `adb` server / daemon**: Does not implement the `localhost:5037` smart-socket server, USB device tracking, or `adb start-server` management.
- **No USB transport**: Only TCP (or caller-supplied `cadb_net_ops_t` stream transports) is supported; no `libusb` / WinUSB / IOKit USB code.
- **No built-in RSA crypto, key storage, or TLS/SPAKE2 implementation in the core**: Private key storage and signing are delegated to `cadb_auth_provider_t` callbacks. The optional `cadb-pairing` module (`-DCADB_BUILD_PAIRING=ON`, link `cadb::pairing`, include `<cadb/pairing.h>`) provides the wireless-debugging pairing state machine and wire codec, while TLS, SPAKE2, HKDF, AES-GCM, and identity storage remain host backend callbacks. See [Optional wireless-debugging pairing](docs/pairing.md).
- **No built-in mDNS / Bonjour / NSD implementation**: `cadb-pairing` defines a discovery backend abstraction for `_adb-tls-connect._tcp` and `_adb-tls-pairing._tcp`; browsing itself uses platform APIs (`NWBrowser`, `NsdManager`, Avahi, etc.) in the host.

### Unsupported behavior and error codes

| Condition | Stable behavior |
| --- | --- |
| Built-in backend was not compiled and `cadb_net_create()` receives `ops == NULL` | Returns `CADB_ERR_NOT_SUPPORTED`; sets `*out_net` to `NULL`. Provide a custom `cadb_net_ops_t` to use the library without a built-in backend. |
| An ADB peer requests the STLS upgrade but the transport has no `start_tls` callback | Returns `CADB_ERR_NOT_SUPPORTED`; the caller must provide a TLS-capable transport or use an already-TLS-connected handle. |
| A 65th stream is opened while 64 are active, or a second operation starts on a stream already in use | Returns `CADB_ERR_BUSY`. Operations on different streams may run concurrently from multiple threads; operations on one stream must be serialized. |
| USB or host-side ADB server | These operations have no public entry point in this version, so cannot be invoked and do not return a runtime error. If a later API exposes one while its backend remains unavailable, it will return `CADB_ERR_NOT_SUPPORTED`. |

## Remote Android App Management

`include/cadb/apps.h` adds task-based APIs for listing apps installed for
Android's primary user (user 0), querying metadata/icons/storage, and
managing packages: `cadb_task_uninstall_app`, `cadb_task_enable_app`,
`cadb_task_disable_app`, `cadb_task_launch_app`,
`cadb_task_force_stop_app`, `cadb_task_clear_app_cache`, and
`cadb_task_clear_app_data`. These commands use ADB shell through cadb;
they do not implement a second ADB protocol. The task runner can be created
with only an ADB handle for these shell-only operations. Existing APK install
still requires a SYNC handle and keeps its existing API and behavior.

```c
cadb_task_config_t task_config = {0};
cadb_task_runner_t *runner = NULL;
cadb_app_info_t apps[128];
cadb_app_query_t query = {0};
size_t count = 0;
bool truncated = false;

task_config.adb = adb;
if (cadb_task_runner_create(&task_config, &runner) != CADB_OK) {
    /* handle error */
}
query.system_filter = CADB_APP_FILTER_USER_ONLY;
query.keyword = "stream"; /* optional package-name substring */
if (cadb_task_query_apps(runner, &query, apps, 128, &count, &truncated,
                         cancel, &task) == CADB_OK) {
    /* inspect count records; check available_fields before using optional data */
}
cadb_task_runner_destroy(runner);
```

The query is bounded: `max_results == 0` uses the default limit of 256,
`CADB_APP_QUERY_MAX_LIMIT` is 4096, and `out_truncated` signals that either
the caller's array, requested result limit, or internal listing capture omitted
matches. Each operation returns a task ID, stage, final state and standard
`cadb_err_t`; command operations also retain separate device stdout/stderr and
the shell exit code in caller-provided buffers. The existing ADB I/O timeout
and cancellation token apply to each operation.

The base `cadb_task_query_apps` result marks app labels and version names
unavailable because ordinary ADB shell listing does not provide those values.
`versionCode` is returned only when the device's `pm list packages
--show-versioncode` output contains a parseable value; older package-manager
implementations fall back to a plain package listing. The system-app and
enabled flags come from Package Manager's `-s` and `-e` filters. Fields are
valid only when their `CADB_APP_FIELD_*` bit is set.

For device-localized application labels, the original PackageManager
`versionName`, PNG icons, and per-volume storage statistics, use the additive,
versioned `cadb_task_query_app_metadata_v1` task after obtaining package names
for display names and icons. Use `cadb_task_query_app_metadata_v2` when version
and storage details are also needed; v1's public layout remains unchanged.
It leaves `cadb_task_query_apps` and its ABI unchanged, reports independent
field availability through a callback, and uses a bounded temporary helper.
Storage statistics require Android API 26+ and a device that permits the ADB
shell identity to query `PACKAGE_USAGE_STATS`; otherwise the affected fields
are unavailable with a per-item error. Ownership, limits, compatibility notes,
and an example are documented in [Installed app metadata](docs/app-metadata.md).

By default, `cadb_task_uninstall_app`, `cadb_task_disable_app`, and
`cadb_task_clear_app_data` first check the system-package listing and
refuse a package identified as a system app with
`CADB_ERR_PERMISSION_DENIED`. If this check fails or its output is incomplete,
the operation fails closed. `allow_system_apps` is an explicit opt-in to issue
the command for system packages; ordinary ADB shell access still cannot bypass
device policy, protected-package restrictions, or OEM limitations.
`cadb_task_enable_app`, `cadb_task_launch_app`, `cadb_task_force_stop_app`,
and `cadb_task_clear_app_cache` do not run the system-package guard;
`cadb_task_clear_app_cache` returns `CADB_ERR_NOT_SUPPORTED` when the target
device does not support `pm clear --cache-only`. Android
does not provide a reliable generic distinction between “critical” and
“non-critical” system packages, so CADB protects all packages classified as
system apps by default. These operations target user 0 only; they do not manage
secondary users or work profiles. Android TV / Google TV builds differ by API
level and vendor: package-manager flags and mutability can vary, and a command
may return a device-side failure even after successful ADB authentication.

The optional OpenSSL CLI sample exposes the operations for manual testing:

```sh
./build/examples/cadb_cli 192.168.1.80 5555 apps user stream
./build/examples/cadb_cli 192.168.1.80 5555 disable com.example.tv
./build/examples/cadb_cli 192.168.1.80 5555 enable com.example.tv
./build/examples/cadb_cli 192.168.1.80 5555 uninstall com.example.tv
# Explicit opt-in for a system package:
./build/examples/cadb_cli 192.168.1.80 5555 disable com.android.tv --allow-system
```

Only use the system override when the target package and device recovery path
are understood. The CLI example is not a replacement for OEM provisioning or
privileged device-management APIs.

`CADB_ERR_NOT_SUPPORTED` is reserved for a known operation or backend that the
current build/transport cannot provide. It is distinct from `CADB_ERR_IO`, which
reports a failed supported operation. Applications can map the stable enum to
their own platform-specific guidance.

## Directory Layout

```text
cadb/
├── CMakeLists.txt
├── LICENSE                     # MIT License
├── Package.swift               # Swift Package Manager manifest (Cadb product)
├── README.md
├── bindings/
│   ├── swift/                  # Official Swift async binding + tests
│   ├── kotlin/                 # Official Kotlin/Android AAR binding + tests
│   └── python/                 # Official Python ctypes binding + tests
├── cmake/
│   ├── cadb.pc.in
│   ├── cadb-pairing.pc.in
│   └── cadbConfig.cmake.in
├── docs/                       # Integration, pairing, stability, distribution
├── packaging/                  # Draft Homebrew formula and vcpkg overlay port
├── include/cadb/               # Public C11 headers (C++ & FFI compatible)
│   ├── cadb.h                  # Umbrella header
│   ├── adb.h                   # Framing, CNXN/AUTH/STLS handshake, streams, exec, mirror helpers
│   ├── discovery.h             # IPv4 range TCP probing
│   ├── forward.h               # TCP stream and single-connection port forwarding
│   ├── pairing.h               # Optional wireless-debugging pairing layer
│   ├── export.h                # Shared/static symbol visibility macros
│   ├── net.h                   # Transport abstraction & built-in backend hook
│   ├── sync.h                  # SYNC file transfer
│   ├── transfer.h              # Tar streaming + resumable transfer
│   ├── task.h                  # APK install, device query and metrics, key/text helpers
│   ├── apps.h                  # Installed-app query, metadata, and package management
│   ├── types.h                 # Error codes, structs, cadb_cancel_t
│   └── version.h               # Version macros & accessors
├── src/                        # Internal implementation (never installed)
├── examples/
│   ├── minimal_connect.c       # Zero-dependency quickstart sample
│   ├── adb_cli.c               # Optional OpenSSL sample for ~/.android/adbkey
│   └── languages/              # C ABI facade and language bridge examples
│       ├── README.md            # Build notes and language index
│       ├── cadb_sample.c/.h     # Example-only C ABI facade
│       ├── android/             # JNI / Java
│       ├── cpp/                 # C++
│       ├── flutter/             # Dart FFI
│       ├── mobile/              # Native AUTH callback adapter
│       ├── objc/                # Objective-C
│       ├── python/              # ctypes
│       ├── react-native/        # JavaScript native-module call
│       ├── rust/                # Rust FFI
│       └── swift/               # Swift bridging header call
├── tests/                      # CTest unit, mock, and fake-adbd integration tests
└── web/                        # Static website, crawler rules, sitemap, and LLM index
```

## Building & Testing

Requirements: C11 compiler (`clang`, `gcc`, or `msvc`) and CMake `>= 3.16`.
Optional: `OpenSSL::Crypto` (`libcrypto`) if you want to build the `cadb_cli` real-device sample.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

The suite includes unit and protocol-mock tests plus a fake-`adbd`
integration test that runs the public API over real loopback sockets
(AUTH, shell/exec, SYNC push/pull/stat/list, APK and split-APK install,
TCP forwarding, concurrent streams, and error injection). CI also runs
a coverage job (`-DCADB_COVERAGE=ON`, gcovr) with line/function
thresholds, Windows MSVC static/shared builds, and the Swift,
Kotlin/Android binding builds. The Python binding has its own test
suite under `bindings/python/tests` (run it locally; a dedicated
Python CI job is not wired up yet).

CI tests run against mocks and a fake `adbd`. Before a release, also
run the real-device suite against a physical TV (CI only compiles it, never runs it):
`-DCADB_BUILD_DEVICE_TESTS=ON`, then
`cadb-device-test <tv-ip>`. See
[docs/device-testing.md](docs/device-testing.md) for the checklist.

On macOS with Homebrew OpenSSL 3 (for `cadb_cli`):

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH="$(brew --prefix openssl@3)"
cmake --build build
ctest --test-dir build --output-on-failure
```

### CMake Options

| Option | Default (Top-Level / Subproject) | Description |
| --- | --- | --- |
| `BUILD_SHARED_LIBS` | `OFF` | Build shared library (`libcadb.so` / `.dylib` / `.dll`) instead of static |
| `CADB_BUILD_TESTS` | `ON` / `OFF` | Build unit tests under `tests/` |
| `CADB_BUILD_EXAMPLES` | `ON` / `OFF` | Build sample binaries under `examples/` |
| `CADB_BUILD_CLI` | `ON` / `OFF` | Build the `cadb` command line tool under `cli/` (OpenSSL optional, for RSA AUTH keys) |
| `CADB_ENABLE_INSTALL` | `ON` / `OFF` | Enable `cmake --install` rules, `cadbConfig.cmake`, and `cadb.pc` |
| `CADB_WITH_POSIX_NET` | `ON` (non-Windows) / `OFF` (Windows) | Compile the built-in POSIX TCP transport |
| `CADB_WITH_WINSOCK_NET` | `ON` (Windows) / `OFF` (non-Windows) | Compile the built-in Winsock TCP transport (links `ws2_32`) |
| `CADB_BUILD_PAIRING` | `OFF` | Build the optional `cadb::pairing` wireless-debugging pairing protocol layer (host supplies TLS/SPAKE2/mDNS backends) |
| `CADB_STRICT_WARNINGS` | `ON` / `OFF` | Enable `-Wall -Wextra -Wpedantic -Wshadow -Wconversion` (or `/W4`) |
| `CADB_ENABLE_SANITIZERS` | `OFF` | Instrument cadb and its tests/examples with AddressSanitizer and UndefinedBehaviorSanitizer (GCC/Clang only) |
| `CADB_COVERAGE` | `OFF` | Build with gcov coverage instrumentation (GCC/Clang, non-MSVC driver) |
| `CADB_BUILD_DEVICE_TESTS` | `OFF` | Build `cadb-device-test`, the real-device suite under `tests/device/` (needs hardware to run; not in CTest, CI only compiles it) |
| `CADB_BUILD_DOCS` | `OFF` | Build the Doxygen API documentation (`docs` target, when Doxygen is found) |

### Address and Undefined Behavior Sanitizer Checks

On GCC or Clang toolchains, enable both sanitizers for the library and test executables:

```sh
cmake -S . -B build-sanitize \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCADB_BUILD_TESTS=ON \
  -DCADB_BUILD_EXAMPLES=OFF \
  -DCADB_ENABLE_SANITIZERS=ON
cmake --build build-sanitize --parallel
ctest --test-dir build-sanitize --output-on-failure
```

Sanitizer instrumentation is opt-in and does not affect normal or downstream builds unless explicitly enabled.

## Integrating into Downstream Projects

### Option 1: `add_subdirectory` or `FetchContent`

When included as a subproject, tests, examples, and install rules default to `OFF`.

```cmake
include(FetchContent)
FetchContent_Declare(
    cadb
    GIT_REPOSITORY https://github.com/weenas/cadb.git
    # Replace with a reviewed immutable release tag or full commit SHA.
    GIT_TAG        <reviewed-tag-or-commit-sha>
)
FetchContent_MakeAvailable(cadb)

target_link_libraries(your_target PRIVATE cadb::cadb)
```

### Option 2: System Install + `find_package`

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build
```

Then in your `CMakeLists.txt`:

```cmake
find_package(cadb REQUIRED)
target_link_libraries(your_target PRIVATE cadb::cadb)
```

Before 1.0, source and binary compatibility are not guaranteed. Downstream apps
should pin an immutable release tag or full commit SHA and update deliberately;
do not track the moving `main` branch. Versioning, ABI/SOVERSION rules, symbol
surface, and deprecation policy are documented in
[API and ABI stability](docs/api-stability.md). See the [integration guide](docs/integration.md) for CMake, pkg-config, SPM, Maven, and manual FFI consumption, and build the Doxygen API reference with `-DCADB_BUILD_DOCS=ON` (target `docs`). cadb is pre-1.0: the public API is not frozen yet and may change in minor releases while it is exercised and tested more broadly. From v0.4.0 onward prebuilt static/shared archives plus Debian packages for macOS, Linux, and Windows are attached to the GitHub Release by the release workflow; see [distribution](docs/distribution.md) for archive names, checksum verification, Homebrew tap, apt/.deb, and vcpkg packaging.

### Option 3: pkg-config

Installed builds ship `cadb.pc` (and `cadb-pairing.pc` when the pairing module
is built):

```sh
cc app.c $(pkg-config --cflags --libs cadb) -o app
# Static build: also pull private link dependencies
cc app.c $(pkg-config --static --cflags --libs cadb) -o app
```

Remote paths passed to SYNC push/pull/stat/list/remove and APK install must be
absolute, contain only ASCII letters, digits, `/`, `_`, `-`, and `.`, and contain
no empty, `.` or `..` path segments. SYNC stat/list also accept `/`.

## Quickstart Samples

### 1. Minimal Zero-Dependency Sample (`examples/minimal_connect.c`)

Connects to an unauthenticated `adbd` TCP endpoint (for example an emulator or `ro.adb.secure=0` target) and runs a shell command:

```sh
./build/examples/cadb_minimal_connect 127.0.0.1 5555 "uname -a"
```

### 2. Real-Device CLI Sample with RSA AUTH (`examples/adb_cli.c`)

Uses `OpenSSL::Crypto` to read `$CADB_KEY` or `~/.android/adbkey` (2048-bit RSA PEM) and talk to real Android / Android TV devices:

```sh
# Print SHA-256 fingerprint of your ADB public key
./build/examples/cadb_cli --key-check

# Query device properties
./build/examples/cadb_cli 192.168.1.80 5555 info

# Run a shell command (shell v2: stdout on stdout, stderr on stderr,
# remote exit code printed and returned as the process exit code)
./build/examples/cadb_cli 192.168.1.80 5555 shell "getprop ro.product.model"

# Push a file via SYNC
./build/examples/cadb_cli 192.168.1.80 5555 push ./app.apk /data/local/tmp/app.apk

# Push + install an APK (and clean up the remote temp file)
./build/examples/cadb_cli 192.168.1.80 5555 install ./app.apk
```

> **Note on ADB AUTH signing**: In the classic ADB protocol, the `AUTH_TOKEN` payload sent by `adbd` is already a 20-byte SHA-1 digest. Your `cadb_sign_fn` callback must sign it directly as PKCS#1 v1.5 `DigestInfo(SHA-1)` (for example via OpenSSL `EVP_PKEY_sign` with `EVP_sha1()`, **not** `EVP_DigestSign`, which would hash the challenge a second time).

### Minimal Code Snippet

```c
#include <cadb/cadb.h>
#include <stdio.h>

int main(void) {
    cadb_net_t *net = NULL;
    cadb_t *adb = NULL;
    cadb_socket_t sock = CADB_INVALID_SOCKET;

    cadb_net_config_t net_cfg = { .default_timeout_ms = 5000 };
    if (cadb_net_create(&net_cfg, &net) != CADB_OK) return 1;

    cadb_endpoint_t ep = { .host = "127.0.0.1", .port = CADB_DEFAULT_PORT };
    if (cadb_net_connect(net, &ep, 5000, NULL, &sock) != CADB_OK) goto cleanup;

    cadb_config_t cfg = {
        .net = net,
        .socket_handle = sock,
        .timeout_ms = 5000,
        /* .auth = { .context = ctx, .sign = my_sign, .get_public_key = my_pubkey }, */
    };
    if (cadb_create(&cfg, &adb) != CADB_OK || cadb_connect(adb, NULL) != CADB_OK) {
        goto cleanup;
    }

    uint8_t out[4096];
    size_t out_len = 0;
    if (cadb_exec(adb, "shell:getprop ro.product.model", out, sizeof(out) - 1, &out_len, NULL) == CADB_OK) {
        out[out_len] = '\0';
        printf("%s", (const char *)out);
    }

cleanup:
    cadb_destroy(adb);
    if (sock != CADB_INVALID_SOCKET) cadb_net_close(net, sock);
    cadb_net_destroy(net);
    return 0;
}
```

## License

`cadb` is released under the [MIT License](LICENSE).
