# Homebrew tap

`cadb.rb` in this directory is the Homebrew formula for cadb: it builds
the shared `libcadb` and `libcadb_pairing` libraries, the headers, the
CMake package and pkg-config files, and the `cadb` command line tool
(with OpenSSL 3 linked in for RSA AUTH key support). It is the source
of truth for the formula published through the `weenas/homebrew-tap`
tap.

## Installing (users)

Once the tap repository exists (see below):

```sh
brew install weenas/tap/cadb
cadb --version
brew test cadb
```

`brew install weenas/tap/cadb` taps `weenas/homebrew-tap`
automatically; there is no need to run `brew tap` first. The formula
builds from the release source tarball, so the first install compiles
cadb locally (a C compiler / Xcode Command Line Tools is required).
No prebuilt bottles are published yet.

## Creating the tap (maintainer, one time)

The tap is a separate public GitHub repository. It does not exist yet;
creating it is a one-time maintainer step:

1. On GitHub, under the `weenas` organization, create a new **public**
   repository named exactly `homebrew-tap`. The `homebrew-` prefix is
   what makes the `weenas/tap` shorthand work. Do not initialize it
   with a README, license, or `.gitignore` (an empty repository keeps
   the first push simple), or initialize it and clone instead.
2. Clone it and copy the formula in as `Formula/cadb.rb`:

   ```sh
   git clone https://github.com/weenas/homebrew-tap.git
   mkdir -p homebrew-tap/Formula
   cp packaging/homebrew/cadb.rb homebrew-tap/Formula/cadb.rb
   cd homebrew-tap
   git add Formula/cadb.rb
   git commit -m "cadb 0.4.1"
   git push origin main
   ```

   (Alternative: `brew tap-new weenas/tap` scaffolds a local tap with
   CI workflows; then copy the formula into its `Formula/` directory
   and push to the `weenas/homebrew-tap` repository.)
3. Verify from a clean state:

   ```sh
   brew tap weenas/tap
   brew audit --strict weenas/tap/cadb
   brew style weenas/tap/cadb
   brew install --build-from-source weenas/tap/cadb
   brew test cadb
   cadb --version
   ```

Before the tap exists, the formula can be tried directly from a cadb
checkout:

```sh
brew install --build-from-source ./packaging/homebrew/cadb.rb
brew test cadb
```

## Updating for a new release (maintainer, every release)

The formula pins an immutable release tag tarball, and its `sha256`
can only be computed after the tag is pushed, so this runs after
tagging `vX.Y.Z` (see the release checklist in
`docs/distribution.md`):

1. Download the tag tarball and compute its hash:

   ```sh
   curl -fsSLO https://github.com/weenas/cadb/archive/refs/tags/vX.Y.Z.tar.gz
   shasum -a 256 vX.Y.Z.tar.gz   # Linux: sha256sum vX.Y.Z.tar.gz
   ```

2. Update `url` (the new tag) and `sha256` in
   `packaging/homebrew/cadb.rb` in this repository and land it
   through the usual pull request flow.
3. Copy the updated formula to `Formula/cadb.rb` in
   `weenas/homebrew-tap`, commit (for example `cadb X.Y.Z`), and push.
4. Verify the published formula:

   ```sh
   brew update
   brew audit --strict weenas/tap/cadb
   brew upgrade cadb   # or: brew install weenas/tap/cadb
   brew test cadb
   cadb --version      # must print the new version
   ```

Do not bump the formula to an unreleased commit or a moving branch
tarball: users must always get a tagged release whose hash matches
the published `sha256`.
