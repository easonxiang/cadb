# cadb Python binding

Official Python binding for cadb. It is a thin, typed `ctypes` wrapper
over the libcadb shared library — the same C core the Swift and
Kotlin/Android bindings use, with no copied sources and no second
protocol implementation. It covers the v0.4.1 session, shell v2, exec,
SYNC push/pull/stat/list/remove, and APK / split-APK install surface
(`connect`, `shell`, `exec`, `push`, `pull`, `stat`, `list_dir`,
`remove_remote`, `install`, `install_multiple`), with progress handlers
and cancellation tokens. TCP port forwarding and newer 0.5.0-dev C APIs
(app management tasks, `cadb_task_query_metrics_v1`, and
`cadb_mirror_read_header`/`cadb_mirror_read_frame`) are not exposed yet
(currently C-only; Python wrappers are pending).

Why `ctypes` instead of a C extension: the public C ABI is already
FFI-shaped (opaque handles, plain structs, callbacks), so a C
extension would add a compiler toolchain at install time and a second
build matrix for no API gain. `ctypes` keeps the binding pure Python
(standard library only), works with any libcadb shared library, and
matches the existing `examples/languages/python` FFI sample. The
trade-off is that a native `libcadb` must be present (see below);
platform wheels bundling it are future work.

## Install

Not yet published to PyPI. From a cadb checkout, build the shared
library and install the binding in editable/development mode:

```sh
cmake -S . -B build -DBUILD_SHARED_LIBS=ON \
  -DCADB_BUILD_TESTS=OFF -DCADB_BUILD_EXAMPLES=OFF -DCADB_BUILD_CLI=OFF
cmake --build build --parallel
pip install -e bindings/python
export CADB_LIBRARY="$PWD/build/libcadb.so"   # .dylib on macOS, cadb.dll on Windows
```

Library resolution order: an explicit `library=` argument, then
`$CADB_LIBRARY`, then a bundled `cadb/_libs/` copy (platform wheels),
then the system library search path (for example a `.deb`, Homebrew,
or `cmake --install`ed libcadb).

The distribution name in `pyproject.toml` is `cadb` (checked
2026-12-21: no matching distribution on PyPI, so the name appeared
unregistered; that is not a reservation). Publishing is deferred
until platform wheels bundling `libcadb` (for example via
cibuildwheel + auditwheel/delocate) and trusted publishing are set
up — a pure-Python wheel alone would silently require a system
libcadb, so it should not be the first thing under that name.

## Use

```python
from cadb import CadbClient

with CadbClient("192.168.1.50") as client:  # numeric IP, port 5555
    result = client.shell("getprop ro.product.model")
    print(result.exit_code, result.stdout_text)
    client.push("/tmp/app.apk", "/data/local/tmp/app.apk",
                progress=lambda p: print(p.percent) or True)
    install = client.install("/tmp/app.apk")
    print(install.output)
```

More of the surface:

```python
client.exec("shell:echo hi")                 # raw service stream -> bytes
client.pull("/sdcard/a.txt", "/tmp/a.txt")   # SYNC pull
client.stat("/sdcard/a.txt")                 # FileStat(exists, mode, size, mtime)
client.list_dir("/sdcard")                   # [DirectoryEntry, ...]
client.remove_remote("/sdcard/a.txt")
client.install_multiple(["base.apk", "split.apk"])  # pm install-multiple
```

Notes:

- Operations are synchronous and block the calling thread; from
  async code use `asyncio.to_thread`. A `CancelToken` can be passed
  to any operation and triggered from another thread; a progress
  handler returning `False` (or raising) cancels the transfer.
- Errors raise `CadbError`, wrapping the C `cadb_err_t` code
  (`error.code` is an `ErrorCode`). A shell command's non-zero exit
  is data (`result.exit_code`), not an exception.
- The built-in transport accepts numeric IPv4/IPv6 hosts only.
- Classic RSA AUTH is supplied by the host through an
  `AuthProvider` (`sign(challenge) -> bytes`,
  `public_key() -> bytes`); cadb never stores private keys.
- Wireless-debugging pairing (SPAKE2/TLS, `cadb-pairing`) is not part
  of this binding yet; pair out of band and use the session APIs
  above.
- Operations on different streams may run concurrently from multiple
  threads; `close()` must not race in-flight operations. After a
  protocol error or a cancelled/timed-out write, discard the client
  and reconnect.
- Requires Python 3.9+; no third-party dependencies.

## Build and test

```sh
cd bindings/python
python3 -m unittest discover -s tests -v
```

The unit tests use a fake libcadb and need no device or native build.
To also run the real-library smoke tests (version/cancel symbols and
a refused loopback connect — still no device), point `CADB_LIBRARY`
at a built shared library as above and re-run the same command.
