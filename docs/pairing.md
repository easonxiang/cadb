# Optional wireless-debugging pairing (`cadb-pairing`)

`cadb-pairing` is an optional protocol layer for Android 11+ wireless
debugging pairing. It is not part of the dependency-free cadb core and is
not included by `cadb/cadb.h`.

Enable it explicitly:

```sh
cmake -S . -B build -DCADB_BUILD_PAIRING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

Link `cadb::pairing` and include `<cadb/pairing.h>`.

## What the module owns

- The pairing state machine: TLS connect, identity check, SPAKE2 exchange,
  encrypted PeerInfo exchange, success/failure reporting.
- The wire codec: 6-byte big-endian packet header and the fixed 8192-byte
  PeerInfo block.
- Protocol constants: `_adb-tls-pairing._tcp` / `_adb-tls-connect._tcp`
  service types, the `adb-label\0` TLS exporter label (10 bytes including
  the trailing NUL), client/server role names including trailing NUL, and
  the HKDF info string.
- Password construction: six ASCII pairing-code bytes followed by 64 TLS
  exporter bytes.
- Timeout/cancellation plumbing, progress states, and failure detail.
  A wrong pairing code is reported as authentication failure; a peer
  fingerprint mismatch is reported separately as identity changed and
  aborts before SPAKE2.

## What the host owns

Everything platform- or security-specific, via `cadb_pairing_backend_t`
and `cadb_pairing_identity_t` callbacks:

- TLS 1.3 transport, certificate handling, and TLS keying-material export.
- SPAKE2 (the Android/BoringSSL Ed25519 variant), HKDF-SHA256, and
  AES-128-GCM.
- RSA identity generation, private-key storage, and the Android ADB
  public-key payload sent in PeerInfo. Private keys never enter cadb.
- mDNS/DNS-SD browsing through `cadb_pairing_discovery_backend_t`
  (for example `NsdManager` on Android, Bonjour/`NWBrowser` on Apple
  platforms, Avahi or a system DNS-SD API elsewhere), including platform
  permissions and lifecycle.
- Trust policy: record the reported peer fingerprint after a successful
  pairing and pass it back as `expected_fingerprint` on later pairings.
  On identity change, decide whether to prompt, re-pair, or refuse; the
  module never silently accepts a changed identity when an expected
  fingerprint is supplied.

## License boundary

The pairing module itself is MIT and contains no third-party code. Host
backends keep their own licenses: for example, a backend built on an
LGPL SPAKE2 library or on Apache-2.0 platform components must satisfy
those components' obligations in the host application. Enabling
`cadb-pairing` does not change the cadb core's zero-dependency status;
users who do not link `cadb::pairing` are unaffected.

## Reference adapter shape

A host adapter typically wires:

- Android: platform TLS (for example Conscrypt) + `NsdManager` discovery +
  host identity storage; SPAKE2 from the host's chosen library.
- iOS/macOS: Network framework/Bonjour + Keychain identity; SPAKE2 from
  the host's chosen implementation.
- Desktop: a TLS/crypto library chosen by the host, with its license
  documented by the host.

Adapters live in host applications, not in cadb, so platform permissions,
key storage, and third-party license obligations stay with the host.
