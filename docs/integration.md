# Integrating libcadb {#integration}

libcadb is consumed six ways. All of them use the same C core; pick the
one that matches your build system. Pin an immutable release tag or full
commit SHA (see [api-stability.md](api-stability.md); cadb is pre-1.0,
so the API is not frozen yet and may change in minor releases).

## CMake (find_package)

Install libcadb first, then:

```cmake
find_package(cadb REQUIRED)
target_link_libraries(app PRIVATE cadb::cadb)
# Optional pairing module, when built with -DCADB_BUILD_PAIRING=ON:
# target_link_libraries(app PRIVATE cadb::pairing)
```

## CMake (FetchContent / add_subdirectory)

```cmake
include(FetchContent)
FetchContent_Declare(cadb
  GIT_REPOSITORY https://github.com/weenas/cadb.git
  GIT_TAG v0.4.1)
FetchContent_MakeAvailable(cadb)
target_link_libraries(app PRIVATE cadb::cadb)
```

Useful options: `BUILD_SHARED_LIBS`, `CADB_BUILD_PAIRING`,
`CADB_WITH_POSIX_NET` / `CADB_WITH_WINSOCK_NET` (built-in TCP backend;
disable both to supply your own transport), `CADB_BUILD_DOCS`.

## pkg-config

```sh
cc app.c $(pkg-config --cflags --libs cadb) -o app
cc app.c $(pkg-config --static --cflags --libs cadb) -o app
# Pairing module: pkg-config --cflags --libs cadb-pairing
```

Static builds define `CADB_STATIC` via the `.pc` Cflags automatically.

## Swift (Swift Package Manager)

Add `https://github.com/weenas/cadb` as a package dependency (from
`0.4.1`) and `import Cadb`. The root `Package.swift` compiles the C core
directly and exposes a type-safe async wrapper. The optional pairing
module is not included. See `bindings/swift/README.md`.

## Kotlin/Android (Maven)

Published to Maven Central by the release workflow, signed with the
project GPG key (first release: v0.4.1; artifact page:
<https://central.sonatype.com/artifact/com.weenas/cadb-android>).
Make sure `mavenCentral()` is among your repositories, then:

```kotlin
// build.gradle.kts
dependencies {
    implementation("com.weenas:cadb-android:0.4.1")
}
```

See `bindings/kotlin/README.md`.

## Python (ctypes)

The binding in `bindings/python` is a pure-Python `ctypes` wrapper
over the libcadb shared library covering the v0.4.1 session, shell v2,
exec, SYNC, and APK/split-APK install surface (TCP forwarding and newer
0.5.0-dev C APIs are C-only, bindings pending).
It is not yet published to PyPI; install it from a checkout
(`pip install -e bindings/python`) and point `CADB_LIBRARY` at a
shared libcadb build (`-DBUILD_SHARED_LIBS=ON`), or install libcadb
system-wide. See `bindings/python/README.md`.

## Prebuilt archives, Homebrew, vcpkg

From v0.4.0 onward, GitHub Releases carry prebuilt static/shared
archives for macOS, Linux, and Windows plus `.deb` packages for Linux
(with `.sha256` files); Homebrew tap and vcpkg packaging lives under
`packaging/`. See
[distribution.md](distribution.md) for details.

## Manual / FFI

Compile the core sources in `src/` except the platform backend you do
not use and except `src/cadb_pairing.c` (that file is the optional
pairing module, built separately): keep exactly one of
`src/cadb_net_posix.c` / `src/cadb_net_winsock.c` for the built-in
backend, or neither if you supply your own transport. Put `include/` on the
include path, define `CADB_STATIC` for static linking, and link
`-lws2_32` on Windows. The public ABI is exactly the `CADB_API`
functions in `include/cadb/*.h`; opaque handles must never be allocated
or inspected by callers. Language samples under `examples/languages/`
show bridge/FFI starting points for Flutter, Rust, Python, and others.

## Building the API documentation

```sh
cmake -S . -B build -DCADB_BUILD_DOCS=ON
cmake --build build --target docs
# HTML output: build/docs/html/index.html
```

Requires Doxygen; the `docs` target is only created when Doxygen is
found, and documentation is never required to build the library.
