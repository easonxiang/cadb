# Homebrew tap

`cadb.rb` in this directory is the formula published through the
`weenas/homebrew-tap` tap:

```sh
brew install weenas/tap/cadb
brew test cadb
```

Release procedure: after tagging `vX.Y.Z`, download the tag tarball,
compute `shasum -a 256`, update `url`/`sha256` in `cadb.rb` here and in
the tap repository (`Formula/cadb.rb`), then run
`brew audit --strict weenas/tap/cadb` and `brew test cadb`.
The sha256 cannot be filled in before the tag exists, so the formula in
this repository carries the previous release hash until the tap update.
