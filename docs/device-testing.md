# Real-device testing

CI tests libcadb against mocks and a fake `adbd` over loopback
sockets. That cannot catch device quirks: real `adbd` builds, AUTH
prompts, shell tool availability (`tar`, `dd`, `cat`), SYNC behavior
on TV firmware, or timing under a real network. The device suite
fills that gap. It is **not** part of CTest and never runs in CI
(CI only compiles it, so platform build breaks are caught) —
it needs physical hardware.

## Build and run

Enable ADB over TCP (or wireless debugging) on the TV first, and note
its IP address. Then:

```sh
cmake -S . -B build \
  -DCADB_BUILD_DEVICE_TESTS=ON \
  -DCADB_BUILD_PAIRING=ON
cmake --build build --target cadb_device_test
./build/tests/device/cadb-device-test 192.168.1.50
```

Options:

| Option | Meaning |
| --- | --- |
| `--port <n>` | adbd TCP port (default 5555) |
| `--timeout <ms>` | per-operation timeout (default 30000) |
| `--key <path>` | ADB RSA private key (default `$CADB_KEY` or `~/.android/adbkey`; needs OpenSSL at build time) |
| `--apk <path>` | APK for the install case (skipped without it) |
| `--package <name>` | package to verify via `pm path` and uninstall after install |
| `--pairing-code <n>` / `--pairing-port <n>` | wireless-debugging pairing code/port shown on the TV |
| `--only <a,b,...>` | run only the named cases |
| `--keep` | keep remote/local artifacts for debugging |

If the TV shows an authorization prompt, accept it; the suite waits
up to 60 s for AUTH. Exit codes: `0` all run cases passed (skips
allowed), `1` at least one failure, `2` usage/connect error. The
last line is machine-readable: `RESULT pass=N fail=N skip=N`.

## Cases

| Case | What it verifies on the real device |
| --- | --- |
| `connect` | ADB handshake, peer banner, `cadb_task_query_device` (model/Android/API) |
| `shell` | shell v2 stdout/stderr separation and exit-code propagation |
| `exec` | raw `shell:` service stream |
| `sync` | SYNC push/stat/list/pull/remove round trip, 600 KiB byte-identical |
| `install` | APK install (`--apk`), optional `pm path` verify + uninstall cleanup |
| `concurrent` | 4 concurrent shell v2 streams on one session |
| `tar` | directory tree transfer (nested/empty/200 KiB), method + fallback reported |
| `resume` | resumable push and pull from a seeded 200 KiB `.cadb-part` staging file |
| `pairing` | pairing codec round trip; with code/port, probes the pairing endpoint. Full SPAKE2 needs a host TLS/SPAKE2 backend, which cadb does not bundle (see `docs/pairing.md`), so the live exchange is reported as SKIP, never faked |
| `forward` | TCP forwarding: a raw CNXN packet round-trips through `cadb_tcp_forward` to the device adbd port (CNXN or AUTH reply accepted; AUTH-required devices answer with an AUTH challenge) (POSIX hosts; SKIP on Windows) |

Every case asserts on content, not just return codes, and the suite
cleans up after itself: the remote scratch directory
`/data/local/tmp/cadb-device-test` and the local temp directory are
removed unless `--keep` is given. The install case uninstalls the
package when `--package` is given.

## Release checklist

Before tagging a release:

1. CI green on the release commit (all platforms, coverage job).
2. Build the device suite from the release commit (above).
3. Run it against at least one real TV:
   `cadb-device-test <tv-ip> --apk <test.apk> --package <pkg>`
   Expect `fail=0`. Note any SKIP and why (no APK, pairing backend,
   Windows forward probe).
4. If the TV firmware is new to the project, also run once with
   `--keep` and eyeball the artifacts, then clean up manually.
5. Record the device model/Android version and the `RESULT` line in
   the release notes or PR description.

## Coverage

Two different numbers matter; do not mix them up.

**Simulated (CI) coverage** — measured with gcovr over `src/` after
the full CTest suite (`-DCADB_COVERAGE=ON -DCADB_BUILD_PAIRING=ON`,
the CI coverage job configuration). Measured 2026-12-20 on the
commit that added this suite: **83.0% lines (3787/4562), 99.5%
functions (213/214), 62.9% branches (2288/3637)**. CI gates at
82% lines / 97% functions. Per-file lows are the error paths:
`cadb_types.c` 65%, `cadb_pairing.c` 77%, `cadb_transfer.c` 78%.

**Device-suite coverage** — the suite cannot produce gcov numbers
against a TV, so it is measured by public-API surface: it directly
calls 36 of the 65 exported symbols in `docs/api-symbols*.txt`
(55%), and indirectly exercises more through the task/sync/transfer
layers (streams, packet codec). What it deliberately does not cover
on-device: app query/metadata tasks, send-key/text, split install,
discovery, TLS upgrade, and the live SPAKE2 pairing exchange — those
remain covered by the fake-adbd/mocks in CI. To measure line
coverage of a device run, build with `-DCADB_COVERAGE=ON`, run the
suite against the TV, then run the same gcovr command as CI; the
result is the union of whatever the device paths touched.
