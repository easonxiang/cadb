# Language integration samples

These examples call the example-only C facade in `cadb_sample.h`. It queries
`ro.product.model` from an **unauthenticated** ADB TCP endpoint, such as a
local emulator or a test device configured without ADB authentication. They
demonstrate how each language crosses the C ABI; they are not complete app
projects or ready-made language bindings. Swift and Kotlin/Android users
should prefer the official bindings in `bindings/swift` and
`bindings/kotlin` (see the repository README).

For a secured device, implement the application's `cadb_auth_provider_t`
callbacks and transport policy in its native layer. The CLI sample
[`examples/adb_cli.c`](../adb_cli.c) shows RSA AUTH with OpenSSL. Keep private
keys and TLS trust decisions in the host application.

## Build the sample facade

The top-level CMake build compiles `cadb_language_sample` when
`CADB_BUILD_EXAMPLES=ON`:

```sh
cmake -S . -B build-language-samples \
  -DCMAKE_BUILD_TYPE=Release \
  -DCADB_BUILD_EXAMPLES=ON \
  -DCADB_BUILD_TESTS=ON
cmake --build build-language-samples --parallel
ctest --test-dir build-language-samples --output-on-failure
```

The sample uses the built-in POSIX transport. POSIX networking is enabled by
default on macOS, Linux, Android, and iOS. For Python and Dart dynamic loading,
configure with `-DBUILD_SHARED_LIBS=ON`; package both the sample facade and its
`cadb` shared-library dependency where the platform requires it. Static linking
is usually simpler for iOS and Android JNI.

## Android CMake integration

Add cadb to the native CMake project used by Gradle, then link the JNI library
against `cadb::cadb`. The small model-query sample also compiles its example C
facade into the JNI library:

```cmake
set(CADB_ROOT "${CMAKE_CURRENT_LIST_DIR}/path/to/cadb")
add_subdirectory("${CADB_ROOT}" cadb)

add_library(cadb_jni SHARED
    "${CADB_ROOT}/examples/languages/android/cadb_jni.c"
    "${CADB_ROOT}/examples/languages/cadb_sample.c"
)
target_include_directories(cadb_jni PRIVATE
    "${CADB_ROOT}/examples/languages"
)
target_link_libraries(cadb_jni PRIVATE cadb::cadb)
```

Point the app module's `externalNativeBuild.cmake.path` at this top-level
`CMakeLists.txt`, and select the ABIs the app ships. Android's CMake/NDK
workflow supports composing native subprojects with `add_subdirectory()` and
linking their targets with `target_link_libraries()` ([Android NDK guide](https://developer.android.com/studio/projects/configure-cmake)).
Keep JNI network work off the UI thread. For production, convert C error codes
to typed Java/Kotlin results rather than returning `null`.

## iOS Xcode and XCFramework integration

Build static device and simulator archives with separate CMake/Ninja build
trees. Set `CADB_ROOT` to the checked-out cadb directory. CMake supports iOS
cross-compilation with Xcode, Ninja, or Unix Makefiles; Ninja gives each SDK a
simple, predictable archive path in this example:

```sh
cmake -S . -B build/ios-device -G Ninja \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphoneos \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCADB_BUILD_TESTS=OFF -DCADB_BUILD_EXAMPLES=OFF \
  -DCADB_ENABLE_INSTALL=OFF
cmake --build build/ios-device --target cadb --parallel

cmake -S . -B build/ios-simulator -G Ninja \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphonesimulator \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCADB_BUILD_TESTS=OFF -DCADB_BUILD_EXAMPLES=OFF \
  -DCADB_ENABLE_INSTALL=OFF
cmake --build build/ios-simulator --target cadb --parallel

xcodebuild -create-xcframework \
  -library build/ios-device/libcadb.a -headers include \
  -library build/ios-simulator/libcadb.a -headers include \
  -output build/Cadb.xcframework
```

Add `Cadb.xcframework` to the Xcode app target's linked frameworks and
libraries. Add a bridging header containing `#include <cadb/cadb.h>` for Swift,
or include the public header from Objective-C. Apple documents static-library
packaging with `xcodebuild -create-xcframework -library ... -headers ...`
([XCFramework guide](https://developer.apple.com/documentation/xcode/creating-a-multi-platform-binary-framework-bundle));
CMake documents iOS cross-compilation and supported generators
([CMake toolchain guide](https://cmake.org/cmake/help/latest/manual/cmake-toolchains.7.html#cross-compiling-for-ios-tvos-visionos-or-watchos)).

## AUTH, TLS, and cancellation callbacks

The mobile key adapter in [mobile/auth_adapter.c](mobile/auth_adapter.c) binds
platform-owned key operations to `cadb_auth_provider_t` without copying a
private key into cadb:

```c
cadb_mobile_key_ops_t key_ops = {
    .context = platform_key_store,
    .sign_sha1_digest = platform_sign_adb_digest,
    .get_adb_public_key = platform_copy_adb_public_key,
};
cadb_config_t config = { .net = net, .socket_handle = socket_handle };
if (cadb_mobile_auth_bind(&config, &key_ops) != CADB_OK) return;
if (cadb_create(&config, &adb) != CADB_OK) return;
```

Keep `key_ops` and its context alive until the session is destroyed. The signing
callback receives ADB's 20-byte SHA-1 challenge and must return an RSA
PKCS#1 v1.5 `DigestInfo(SHA-1)` signature without hashing the challenge a
second time; the public-key callback returns the ADB-encoded public key. On
iOS, implement those operations with the app's Keychain/SecKey identity. On
Android, keep the private key in Android Keystore and bridge the signing result
back through JNI. The callback contract is the same on both platforms; the
OpenSSL CLI sample shows the digest-signing semantics.

For TLS, provide the complete `cadb_net_ops_t` custom transport when the
platform owns the socket. Its `connect` callback may return an already-TLS
connected handle after the app performs pairing and peer validation. The
optional `start_tls` callback is for the ADB STLS upgrade and must perform
certificate/peer validation itself. Both forms must honor the supplied timeout
and cancellation token. Pairing and wireless-debugging identity management are
outside cadb.

Create one `cadb_cancel_t` for the background operation and pass it to connect,
stream, or task calls. A cancel button may call `cadb_cancel_trigger()` from
the UI thread; wait for the worker to return before destroying the token. Do
not destroy or replace a token while a call is still using it.

## MIT notice in closed-source apps

cadb's MIT license permits use in closed-source applications. When distributing
the library or substantial portions of it, include the repository's
[`LICENSE`](../../LICENSE) copyright and permission notice in the app's
third-party notices or open-source licenses screen. The license does not
require publishing the host application's source code. See the
[MIT License text](https://opensource.org/license/mit).

## Samples

| Language / bridge | Example | Integration note |
| --- | --- | --- |
| C AUTH adapter | [auth_adapter.c](mobile/auth_adapter.c) | Binds native key-store callbacks without exposing private keys to cadb. |
| C++ | [query_model.cpp](cpp/query_model.cpp) | Links to the C facade; cadb's public headers use `extern "C"`. |
| Objective-C | [query_model.m](objc/query_model.m) | Calls the C ABI directly from an Apple native source file. |
| Swift | [QueryModel.swift](swift/QueryModel.swift) | Add `cadb_sample.h` to a bridging header and link the facade. |
| Android JNI / Java | [cadb_jni.c](android/cadb_jni.c), [NativeBridge.java](android/NativeBridge.java) | JNI converts Java strings and forwards to the C facade. |
| Flutter / Dart FFI | [query_model.dart](flutter/query_model.dart) | Uses `dart:ffi` and `package:ffi`; select the library name for the target. |
| React Native | [query_model.ts](react-native/query_model.ts) | JS calls a native module; implement that module on iOS and Android using the C facade. |
| Rust | [query_model.rs](rust/query_model.rs) | Declares the small C ABI function with `extern "C"`. |
| Python | [query_model.py](python/query_model.py) | Uses `ctypes` to load the shared facade. |

### Android JNI wiring

For a production JNI library, add cadb as a CMake subdirectory and link directly
against the core target. The complete sample wiring is in
[Android CMake integration](#android-cmake-integration).

```cmake
add_subdirectory(path/to/cadb cadb)
add_library(cadb_jni SHARED android/cadb_jni.c)
target_link_libraries(cadb_jni PRIVATE cadb::cadb)
```

The Java class loads `cadb_jni`; keep network calls off the Android UI thread.
For production, translate `CADB_ERR_*` results into Java exceptions or typed
results instead of returning `null`.

### Objective-C and Swift wiring

Link `cadb_language_sample` and `cadb` into the target. For Swift, add
`cadb_sample.h` to the target's bridging header, then call the C function from
[QueryModel.swift](swift/QueryModel.swift). For a production iOS app, replace
the sample's POSIX transport with a transport backed by Network.framework when
that better fits the app's networking model.

### Flutter and React Native

Flutter calls the exported function through Dart FFI. Add the `ffi` package to
the Flutter app (`flutter pub add ffi`) before using the example. React Native
calls a platform native module; the TypeScript example shows the JS-facing
call, while the iOS and Android module implementations should perform the C
call on a background queue/thread and convert errors into rejected promises.

### Rust and Python

For Rust, link the CMake-produced native libraries and add their directory to
the Rust link search path. For Python, build shared libraries and set
`CADB_SAMPLE_LIBRARY` to the facade library path; also configure the platform's
dynamic-loader path for `libcadb` if needed.

All sample hosts use a numeric IP address because the built-in POSIX backend
does not perform DNS resolution. Replace the sample endpoint with one reachable
from the app or development machine.
