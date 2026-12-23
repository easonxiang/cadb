# cadb Swift binding

Official Swift Package Manager binding for cadb. The root `Package.swift`
compiles the C core from the existing `src/` tree (POSIX backend) with the
existing `include/` headers — no copied sources — and this directory holds
the Swift wrapper (`Cadb`) and its tests.

## Use

Add `https://github.com/weenas/cadb` as a package dependency (from version
0.4.1) and import the `Cadb` product:

```swift
import Cadb

let client = try CadbClient(host: "192.168.1.50") // numeric IP, port 5555
try await client.connect()
let result = try await client.shell("getprop ro.product.model")
print(result.exitCode, String(decoding: result.stdout, as: UTF8.self))
try await client.push(localPath: "/tmp/app.apk",
                      remotePath: "/data/local/tmp/app.apk") { progress in
    print(progress.percent)
    return true // return false to cancel
}
let install = try await client.install(apkPath: "/tmp/app.apk")
print(install.output)
client.close()
```

## Notes

- All operations are `async` and honor Swift task cancellation (wired to
  cadb cancellation tokens). Errors are `CadbError` values wrapping the
  C `cadb_err_t` codes.
- The built-in transport accepts numeric IPv4/IPv6 hosts only.
- Classic RSA AUTH is supplied by the host through `CadbAuthProvider`;
  cadb never stores private keys.
- Wireless-debugging pairing (SPAKE2/TLS, `cadb-pairing`) is not part of
  this binding yet; pair out of band and use the session APIs above.
- API coverage: covers the v0.4.1 session, shell/exec, SYNC, APK /
  split-APK install, and TCP forwarding surface (`connect`, `shell`,
  `exec`, `push`, `pull`, `stat`, `list`, `removeRemote`, `install`,
  `installMultiple`, `openTCPStream`, `forward`). Newer 0.5.0-dev C APIs
  (app management tasks, `cadb_task_query_metrics_v1`, and
  `cadb_mirror_read_header`/`cadb_mirror_read_frame`) are currently
  C-only; Swift wrappers are pending.
- Operations on different streams may run concurrently; `close()` must
  not race in-flight operations. After a protocol error or a
  cancelled/timed-out write, discard the client and reconnect.
- Platforms: macOS 13+, iOS 16+, tvOS 16+.
