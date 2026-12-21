# cadb command line tool

`cadb` is a single-binary ADB-over-TCP client built on libcadb. It talks
directly to adbd on the device: there is no host `adb` server, no USB
transport, and nothing to install on the device. Enable ADB over TCP on
the device (for example `adb tcpip 5555` once over USB, or the TV's
developer options), then point the tool at it.

Build it with the rest of the project (on by default for top-level
builds, `-DCADB_BUILD_CLI=OFF` to skip):

```sh
cmake -S . -B build
cmake --build build --parallel
./build/cli/cadb --help
```

## Global options

Global options come before the command:

| Option | Meaning |
| --- | --- |
| `-H`, `--host <host>` | Device host (`$CADB_HOST`; default: see below) |
| `-P`, `--port <port>` | Device port (default `5555`, `$CADB_PORT`) |
| `-s <host[:port]>` | Device endpoint, adb-style (`[ipv6]:port` works) |
| `--timeout <ms>` | Per-operation timeout (default `30000`) |
| `--key <path>` | RSA AUTH key (see below) |

Hosts must be numeric IPv4/IPv6 addresses: the built-in transport does
not resolve DNS names, so timeouts and cancellation stay exact.

Device selection works like `adb`: `cadb connect <host[:port]>`
remembers the device (in `~/.cadb/devices`, or `$CADB_STATE`), and
later commands use it without `-s`: the most recently connected
device is the default when it is online, otherwise the only online
known device. `-s`/`-H`/`$CADB_HOST` always win. If the known-device
list cannot be saved, `connect` warns with the state path instead of
failing silently. `cadb disconnect [host[:port]]` forgets one
known device, or all of them without an argument.

## Commands

```sh
cadb connect 192.168.1.20:5555        # handshake + remember the device
cadb devices                          # list known devices and status
cadb devices --subnet 192.168.1       # scan a /24, remember what answers
cadb shell getprop ro.product.model   # default device, no -s needed
cadb shell                            # interactive PTY shell
cadb exec "shell:echo hi"             # raw ADB service
cadb push app.apk /data/local/tmp/app.apk
cadb push ./tree /data/local/tmp/tree        # directory tree
cadb pull /sdcard/Download/log.txt ./log.txt
cadb push big.bin /data/local/tmp/big.bin --resume
cadb stat /data/local/tmp/app.apk
cadb list /data/local/tmp
cadb install app.apk
cadb install base.apk split_config.apk   # split set
cadb forward 8080 8080                    # until Ctrl-C
cadb forward --once 8080 8080             # one connection
cadb -s 192.168.1.30 shell            # pick one of several online devices
cadb disconnect 192.168.1.20:5555     # forget a known device
cadb version
```

Notes:

- `shell <command>` uses shell v2: stdout and stderr stay separate and
  the process exit code is the remote command's exit code. Output is
  buffered (4 MiB per stream); truncation is reported on stderr. The
  interactive form (no command, stdin/stdout on a terminal) allocates
  a device PTY (`shell,v2,pty,TERM=...`): the local terminal switches
  to raw mode, keystrokes and window-size changes are forwarded, and
  Ctrl-C/Ctrl-D go to the remote shell like `adb shell`. With
  non-TTY stdin it falls back to one shell v2 command per line.
- `push`/`pull` accept files and directory trees. By default they
  stream a tar archive through the device `tar` and fall back to
  recursive SYNC; `--tar` and `--sync` force a method, and `--resume`
  makes a single-file transfer resumable via a verified
  `.cadb-part` staging file (see [transfer.md](transfer.md)).
  `push` also accepts `--mode <octal>` (default `0644`). The summary
  line reports the method used, bytes, and file count.
- `install` with one APK uses the single-APK task; with several it
  installs them together as a split set (`pm install-multiple`).
  Remote temp files are cleaned up either way.
- `forward` listens on `127.0.0.1` only and bridges connections one at
  a time over the single ADB session; `--once` exits after the first
  connection, which suits scripting and tests.
- `devices` probes each known device with a short handshake and
  reports `device` or `offline`. `devices --subnet` probes each host
  once with a short timeout; a hit only means the port is open, not
  that ADB authenticated, and hits are remembered as known devices.
  The scan is sequential, so a quiet subnet takes a while.
- `pair` is a placeholder: wireless-debugging pairing needs a
  SPAKE2/TLS backend and identity storage, which libcadb deliberately
  leaves to the host (see [pairing.md](pairing.md)). The command
  explains this and exits with code 3. Pair with another tool, then
  connect to the paired endpoint.

## Authentication

Devices with `ro.adb.secure=1` require RSA AUTH. When OpenSSL was
available at build time, the CLI loads a 2048-bit RSA PEM key from
`--key`, else `$CADB_KEY`, else `~/.android/adbkey` when it exists, and
answers AUTH challenges with it; accept the authorization prompt on
the device once. Without OpenSSL or without a key file the CLI still
connects to devices that do not require AUTH (common for Android TVs
with ADB over TCP enabled) and reports a clear error otherwise.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | Success (for `shell`, the remote command exited 0) |
| 1 | Operation error (connect, handshake, transfer, install, ...) |
| 2 | Usage error |
| 3 | Not supported (`pair` placeholder) |
| other | `shell` propagates the remote exit code (capped at 255) |
