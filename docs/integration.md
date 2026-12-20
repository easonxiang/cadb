# Integrating libcadb {#integration}

libcadb is consumed five ways. All of them use the same C core; pick the
one that matches your build system. Pin an immutable release tag or full
commit SHA until 1.0 (see [api-stability.md](api-stability.md)).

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
  GIT_TAG v0.3.0)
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
`0.3.0`) and `import Cadb`. The root `Package.swift` compiles the C core
directly and exposes a type-safe async wrapper. The optional pairing
module is not included. See `bindings/swift/README.md`.

## Kotlin/Android (Maven)

Coordinates `com.weenas:cadb-android` are configured; Maven Central
publication is pending account setup, so build from source or
`publishToMavenLocal` for now:

```kotlin
dependencies { implementation("com.weenas:cadb-android:0.3.0") }
```

See `bindings/kotlin/README.md`.

## Prebuilt archives, Homebrew, vcpkg

From the next tagged release onward, GitHub Releases carry prebuilt
static/shared archives for macOS, Linux, and Windows (with `.sha256`
files; v0.3.0 predates the release workflow); draft Homebrew and vcpkg
packaging lives under `packaging/`. See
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
