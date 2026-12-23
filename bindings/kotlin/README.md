# cadb Kotlin/Android binding

Official Kotlin/Android binding for cadb. The Android library (AAR) in
`cadb-android/` compiles the C core from the repository root via
`externalNativeBuild` CMake — no copied sources — with a thin JNI shim
(`src/main/cpp/cadb_jni.c`) that only marshals values. It exposes the
v0.4.1 `CadbClient` coroutines API (`connect`, `shell`, `exec`, `push`,
`pull`, `stat`, `list`, `removeRemote`, `install`, `installMultiple`,
`openTcpStream`, `forward`). Newer 0.5.0-dev C APIs (app management
tasks, `cadb_task_query_metrics_v1`, and
`cadb_mirror_read_header`/`cadb_mirror_read_frame`) are currently C-only;
Kotlin wrappers are pending.

## Use

Published to Maven Central since v0.4.1 (`com.weenas:cadb-android`),
signed by the release workflow. To build from source or publish to
your local Maven repository instead:

```sh
cd bindings/kotlin
./gradlew :cadb-android:publishToMavenLocal
```

With `mavenCentral()` in your repositories:

```kotlin
// build.gradle.kts
dependencies {
    implementation("com.weenas:cadb-android:0.4.1")
}
```

```kotlin
import com.weenas.cadb.CadbClient

val client = CadbClient(host = "192.168.1.50") // numeric IP, port 5555
client.connect()
val result = client.shell("getprop ro.product.model")
println("${result.exitCode} ${result.stdout.decodeToString()}")
client.push(localPath = "/tmp/app.apk", remotePath = "/data/local/tmp/app.apk") { progress ->
    println(progress.percent)
    true // return false to cancel
}
val install = client.install(apkPath = "/tmp/app.apk")
println(install.output)
client.close()
```

## Notes

- All operations are `suspend` functions on `Dispatchers.IO` and honor
  coroutine cancellation (wired to cadb cancellation tokens). Errors
  are `CadbException` values wrapping the C `cadb_err_t` codes.
- The built-in transport accepts numeric IPv4/IPv6 hosts only.
- Classic RSA AUTH is supplied by the host through `CadbAuthProvider`;
  cadb never stores private keys.
- Wireless-debugging pairing (SPAKE2/TLS, `cadb-pairing`) is not part
  of this binding yet; pair out of band and use the session APIs above.
- Operations on different streams may run concurrently; `close()` must
  not race in-flight operations. After a protocol error or a
  cancelled/timed-out write, discard the client and reconnect.
- minSdk 24; ABIs: armeabi-v7a, arm64-v8a, x86, x86_64.

## Build and test

```sh
cd bindings/kotlin
./gradlew :cadb-android:assembleRelease :cadb-android:testReleaseUnitTest
```

Requires JDK 17 and an Android SDK with platform 34, NDK
26.3.11579264, and CMake 3.22.1.
