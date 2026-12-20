# libcadb API and ABI stability policy

`cadb` is distributed as the C library **libcadb** (CMake target
`cadb::cadb`, pkg-config module `cadb`), plus the optional
**libcadb_pairing** (`cadb::pairing`, pkg-config module `cadb-pairing`)
built with `-DCADB_BUILD_PAIRING=ON`. The Swift and Kotlin bindings are
versioned with the library and follow the same policy.

## Versioning

libcadb follows [Semantic Versioning](https://semver.org/):

- **Patch** (`1.0.x`): bug fixes only. No API or ABI changes; upgrading is
  always safe.
- **Minor** (`1.x.0`): additive, backward-compatible API/ABI changes only
  (new functions, new enum values appended, new versioned structs).
  Existing symbols, signatures, struct layouts, and enum values do not
  change.
- **Major** (`x.0.0`): breaking API/ABI changes only here.

**1.0 API freeze.** From v1.0.0 the public C API in `include/cadb/*.h`
(core and the optional `cadb-pairing` module, as listed in
`api-symbols.txt` / `api-symbols-pairing.txt`) is frozen for the whole
1.x series under the rules above. Anything that would break source or
binary compatibility waits for 2.0.

The version is available at compile time (`CADB_VERSION_MAJOR/MINOR/PATCH`,
`CADB_VERSION_STRING` in `<cadb/version.h>`) and at run time
(`cadb_version_string()`, `cadb_version_number()`).

Downstream projects should pin an immutable release tag (e.g. `v1.0.0`)
or a full commit SHA; do not track the moving `main` branch.

## ABI rules

- The public ABI surface is exactly the `CADB_API`-annotated functions in
  `include/cadb/*.h`, listed in [api-symbols.txt](api-symbols.txt) (core)
  and [api-symbols-pairing.txt](api-symbols-pairing.txt) (pairing). A CTest
  check (`cadb_test_api_surface`) fails if the headers, the manifests, or —
  for shared builds on Linux/macOS — the exported dynamic symbols drift
  apart. Internal symbols are hidden (`-fvisibility=hidden` /
  `__declspec(dllexport)` only on `CADB_API` declarations).
- Shared-library `SOVERSION` tracks the ABI epoch: `major` from 1.0 on
  (`libcadb.so.1` for the whole 1.x series). A new SOVERSION means
  binaries must be relinked and only happens at a major release.
- Opaque handle types (`cadb_t`, `cadb_stream_t`, `cadb_net_t`,
  `cadb_sync_t`, `cadb_task_runner_t`, `cadb_cancel_t`) may change layout
  freely; never allocate, copy, or inspect them.
- Caller-allocated public structs are part of the ABI. Fields are never
  removed or reordered within an ABI epoch; new fields, when unavoidable,
  are appended and versioned (see the `*_v1`/`*_v2` app-metadata structs,
  whose layouts are frozen once published). Zero-initialize config structs
  (`{0}`) so appended fields default safely.
- Enum values (`cadb_err_t` and friends) are append-only within an epoch;
  existing numeric values never change.
- Callback signatures in public structs are ABI; they change only with a
  new struct version or a new ABI epoch.

## Deprecation

- Deprecated APIs are marked in the header comment and release notes, keep
  working until the next major release, and are removed only there.
- Behavior changes that could break working callers (error-code mapping,
  timeout/cancellation semantics, ownership rules) are treated as breaking
  changes even if the ABI is unchanged.

## Consuming libcadb

- **CMake**: `find_package(cadb)` + `target_link_libraries(app cadb::cadb)`
  (and `cadb::pairing` when built), or `add_subdirectory`/`FetchContent`.
  The targets propagate include paths and, for static builds, the
  `CADB_STATIC` compile definition.
- **pkg-config**: `pkg-config --cflags --libs cadb` (add `--static` for a
  static build to also get private link dependencies). The `.pc` file
  carries `-DCADB_STATIC` in `Cflags` for static builds.
- **Manual / FFI**: link `libcadb` and include `<cadb/cadb.h>`. When
  linking the **static** library on Windows, define `CADB_STATIC` before
  including the headers, otherwise declarations are `__declspec(dllimport)`
  and will not link. Never define `CADB_BUILDING_LIB` in consumer code; it
  is for building libcadb itself.
