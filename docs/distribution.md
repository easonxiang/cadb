# Distribution {#distribution}

libcadb ships as source, as prebuilt archives attached to GitHub
Releases, and through package-manager drafts kept in `packaging/`.
Until 1.0, pin an immutable release tag or full commit SHA (see
[api-stability.md](api-stability.md)).

## Prebuilt archives

Pushing a `vX.Y.Z` tag runs `.github/workflows/release.yml`, which
builds static and shared archives (core plus the optional
`cadb-pairing` module) for each platform and attaches them, with a
matching `.sha256` file, to the GitHub Release for that tag:

| Platform | Static | Shared |
| --- | --- | --- |
| Linux x86_64 | `cadb-<version>-linux-x86_64-static.tar.gz` | `cadb-<version>-linux-x86_64-shared.tar.gz` |
| macOS arm64 | `cadb-<version>-macos-arm64-static.tar.gz` | `cadb-<version>-macos-arm64-shared.tar.gz` |
| macOS x86_64 | `cadb-<version>-macos-x86_64-static.tar.gz` | `cadb-<version>-macos-x86_64-shared.tar.gz` |
| Windows x86_64 | `cadb-<version>-windows-x86_64-static.zip` | `cadb-<version>-windows-x86_64-shared.zip` |

Each archive contains one top-level directory with the install tree:
`include/cadb/*.h`, the library under `lib/` (the DLL under `bin/` on
Windows), the CMake package under `lib/cmake/cadb/`, pkg-config files
under `lib/pkgconfig/`, plus `LICENSE` and `README.md`. Verify a
download before use:

```sh
sha256sum -c cadb-<version>-<platform>-<linkage>.tar.gz.sha256
# macOS: shasum -a 256 -c <archive>.sha256
```

Then point CMake or pkg-config at the extracted directory:

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/cadb-<version>-<platform>-<linkage>
PKG_CONFIG_PATH=/path/to/cadb-<version>-<platform>-<linkage>/lib/pkgconfig \
  pkg-config --cflags --libs cadb
```

Static consumers get `CADB_STATIC` from the CMake target and the
pkg-config Cflags automatically; on Windows a static link also needs
`ws2_32`, which both integrations already propagate.

Pull requests that touch the packaging inputs and manual
`workflow_dispatch` runs build the same archives but keep them as
workflow artifacts only, so packaging changes are verified before a
tag publishes anything. The workflow refuses to publish when the tag
does not match the CMake project version.

## Homebrew (draft)

`packaging/homebrew/cadb.rb` is a draft formula, not yet submitted to
homebrew-core or published in a tap. Try it from a checkout:

```sh
brew install --build-from-source ./packaging/homebrew/cadb.rb
brew test cadb
```

Before publishing, bump `url`/`sha256` to the release being packaged
and run `brew audit --strict cadb`.

## vcpkg (draft overlay port)

`packaging/vcpkg/ports/cadb/` is a draft overlay port, not yet
submitted to microsoft/vcpkg:

```sh
vcpkg install cadb --overlay-ports=packaging/vcpkg/ports
vcpkg install cadb[pairing] --overlay-ports=packaging/vcpkg/ports
```

Before submitting upstream, replace the `SHA512` placeholder in
`portfile.cmake` with the hash vcpkg reports for the release tarball.

## Release checklist

1. Bump the version in `CMakeLists.txt` (and the binding manifests and
   packaging drafts that name it).
2. Merge to `main` with CI green, then tag `vX.Y.Z` and push the tag.
3. The Release workflow creates the GitHub Release when missing and
   attaches the eight archives plus their `.sha256` files.
4. Update the Homebrew formula `url`/`sha256` and the vcpkg port
   version/`SHA512` for the new release.
