# Distribution {#distribution}

libcadb ships as source and through package managers (Maven Central,
Homebrew tap, Debian packages, vcpkg draft in `packaging/`). From
v0.4.0 onward prebuilt archives and `.deb` packages are attached to
GitHub Releases by the release workflow. cadb is pre-1.0, so the
public API is not frozen yet and may change in minor releases. Pin an
immutable release tag or full commit SHA (see
[api-stability.md](api-stability.md)).

## Prebuilt archives

Pushing a `vX.Y.Z` tag runs `.github/workflows/release.yml`, which
builds static and shared archives (core plus the optional
`cadb-pairing` module) for each platform and attaches them, with a
matching `.sha256` file, to the GitHub Release for that tag:

| Platform | Static | Shared |
| --- | --- | --- |
| Linux x86_64 | `cadb-<version>-linux-x86_64-static.tar.gz` | `cadb-<version>-linux-x86_64-shared.tar.gz` |
| Linux arm64 | `cadb-<version>-linux-arm64-static.tar.gz` | `cadb-<version>-linux-arm64-shared.tar.gz` |
| macOS arm64 | `cadb-<version>-macos-arm64-static.tar.gz` | `cadb-<version>-macos-arm64-shared.tar.gz` |
| macOS x86_64 | `cadb-<version>-macos-x86_64-static.tar.gz` | `cadb-<version>-macos-x86_64-shared.tar.gz` |
| Windows x86_64 | `cadb-<version>-windows-x86_64-static.zip` | `cadb-<version>-windows-x86_64-shared.zip` |

Each archive contains one top-level directory with the install tree:
`include/cadb/*.h`, the library under `lib/` (the DLL under `bin/` on
Windows), the `cadb` command line tool under `bin/`, the CMake package
under `lib/cmake/cadb/`, pkg-config files under `lib/pkgconfig/`, plus
`LICENSE` and `README.md`. See [cli.md](cli.md) for CLI usage. Verify a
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

Manual `workflow_dispatch` runs build the same archives but keep them
as workflow artifacts only, so packaging changes can be verified
before a tag publishes anything. The workflow does not run on pull
requests. The workflow refuses to publish when the tag
does not match the CMake project version.

## Homebrew

Distributed through the `weenas/homebrew-tap` tap (formula source of
truth: `packaging/homebrew/cadb.rb`, currently pinned to the v0.4.0
tag tarball; it stays on v0.4.0 until the v0.4.1 tag exists, then
its `url`/`sha256` are updated per the procedure below). The formula builds the shared libraries and the `cadb`
CLI from source, with OpenSSL 3 for RSA AUTH key support:

```sh
brew install weenas/tap/cadb
cadb --version
brew test cadb
```

After tagging a release, compute the tag tarball's `sha256`, update
the formula `url`/`sha256` in this repository, copy it to
`Formula/cadb.rb` in the tap, and verify with
`brew audit --strict weenas/tap/cadb` and `brew test cadb`. The
one-time tap creation steps and the full per-release procedure are in
`packaging/homebrew/README.md`.

## Debian / Ubuntu (.deb, apt)

Each release attaches `cadb_<version>_amd64.deb` and
`cadb_<version>_arm64.deb` (library, headers, CMake/pkg-config files,
pairing module, and the `cadb` CLI under `/usr`), built by
`packaging/debian/build-deb.sh` from the shared Linux install tree:

```sh
sudo apt install ./cadb_0.4.1_amd64.deb
cadb version
```

There is no hosted apt repository yet; install the `.deb` from the
GitHub Release (verify it against the release `SHA256SUMS`).

## Maven Central (Kotlin/Android)

`com.weenas:cadb-android` (first published release: 0.4.1; consumers add `implementation("com.weenas:cadb-android:0.4.1")` with the `mavenCentral()` repository) is published to Maven Central by the release
workflow on every `vX.Y.Z` tag, signed with the project GPG key
(secrets `MAVEN_CENTRAL_USERNAME`/`MAVEN_CENTRAL_PASSWORD`,
`GPG_PRIVATE_KEY`/`GPG_PASSPHRASE`), via the Central Portal staging
API. Central may take a while to sync after the workflow finishes.
Manual `workflow_dispatch` runs publish to Maven Central only when the
`publish_maven` input is set, which backfills a release whose tag
predates the Maven job (for example v0.4.0) without moving the tag.
The GitHub Release also carries a `SHA256SUMS` file covering every
attached archive; verify downloads with `sha256sum -c SHA256SUMS`.

## PyPI (Python, not yet published)

The Python binding (`bindings/python`, distribution name `cadb`) is
not yet published to PyPI. Publishing is deferred until platform
wheels bundling `libcadb` and trusted publishing are set up, so the
first release under that name is not a pure-Python wheel that
silently requires a system libcadb. Until then, install from a
checkout as described in `bindings/python/README.md`.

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
   packaging that name it).
2. Merge to `main` with CI green, then tag `vX.Y.Z` and push the tag.
   The workflow refuses to publish when the tag does not match the
   CMake project version.
3. The Release workflow creates the GitHub Release and attaches the
   ten archives, the two `.deb` packages, per-file `.sha256` files and
   `SHA256SUMS`; the Maven job publishes `com.weenas:cadb-android`.
4. Update the Homebrew formula `url`/`sha256` from the pushed tag
   tarball (here and in the `weenas/homebrew-tap` tap; see
   `packaging/homebrew/README.md`) and the vcpkg port
   version/`SHA512` for the new release.
