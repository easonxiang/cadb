# Tar streaming and resumable transfer

`cadb_transfer_push()` / `cadb_transfer_pull()` (declared in
`<cadb/transfer.h>`) move a single file or a whole directory tree.
The destination path is the copy itself, not a parent directory the
copy is placed inside: pushing `./tree` to `/data/local/tmp/tree`
creates `/data/local/tmp/tree` with the contents of `./tree`.

## Methods

| Method | Behavior |
| --- | --- |
| `CADB_TRANSFER_AUTO` (default) | Stream a ustar archive through the device `tar` command over one shell v2 stream; fall back to recursive SYNC when tar is missing or the tar stream fails. The result reports `fell_back`. |
| `CADB_TRANSFER_TAR` | Tar only; failures are returned without fallback. |
| `CADB_TRANSFER_SYNC` | Recursive SYNC push/pull only (one stream per file). |

Tar streaming avoids per-file SYNC round trips and the 64 KiB SYNC
chunk cadence, which is where the speedup comes from on trees with
many or large files. The archive is generated and parsed in-process
(ustar, including prefix-split long names, GNU longname and pax
`path=` entries on read); no host `tar` binary is needed. Device
commands used: `tar -xf - -C <dir>` (push, archive on stdin) and
`tar -cf - -C <dir> <name>` (pull, archive on stdout), probed first
with `command -v tar`.

Safety on extraction: absolute and `..` entry names are rejected,
symlink/hardlink/device entries are skipped (never created), and
permission bits are applied masked to `0777` on POSIX hosts.
Symlinks inside a pushed tree are skipped. Remote paths follow the
usual safe-path rules (`[A-Za-z0-9/_.-]`, absolute, no `.`/`..`
segments); entry names inside a tree may contain other characters
on the tar path, while the SYNC fallback requires every remote path
it builds to satisfy the safe-path rules.

## Resumable single-file transfer

With `CADB_TRANSFER_FLAG_RESUME` (files only; directories return
`CADB_ERR_INVALID_ARGUMENT`), data lands in a staging file
`<destination>.cadb-part` and is renamed over the destination only
after the final size is verified. An interrupted transfer therefore
leaves the staging file for the next run instead of a truncated
destination.

On the next run the staging size is the resume offset, after chunk
verification: the first and last chunks already present (chunk size
configurable, default 256 KiB) are read back with `dd` and compared
byte for byte with the expected bytes. A mismatch restarts from
offset 0. The remaining bytes are appended through a shell v2
stream (`cat >>` on push, `dd` from the last 4096-byte boundary of the verified
prefix on pull). The result reports `resumed_bytes` and the bytes actually
moved by the call. When the device lacks `dd`/`cat`, AUTO falls
back to a plain SYNC file transfer (`fell_back` is set).

## CLI

```sh
cadb -s 192.168.1.20 push ./tree /data/local/tmp/tree
cadb -s 192.168.1.20 pull /sdcard/Download ./Download
cadb -s 192.168.1.20 push big.bin /data/local/tmp/big.bin --resume
cadb -s 192.168.1.20 pull /data/local/tmp/big.bin ./big.bin --resume
cadb -s 192.168.1.20 push app.apk /data/local/tmp/app.apk --sync
```

`--tar` forces tar streaming, `--sync` forces recursive SYNC, and
`--resume` enables resumable single-file transfer. The summary line
reports the method actually used, bytes moved, file count, and
resumed bytes when applicable.
