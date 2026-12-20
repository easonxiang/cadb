// swift-tools-version: 5.9
// SPDX-License-Identifier: MIT
import PackageDescription

// Swift Package Manager manifest for the cadb Swift binding.
//
// The C core is compiled directly from the existing src/ tree (POSIX
// backend; the Winsock backend and the optional cadb-pairing module are
// not part of the Swift package) with the existing include/ headers, so
// there is a single copy of the C sources. The Swift wrapper lives in
// bindings/swift/Sources/Cadb.
let package = Package(
    name: "Cadb",
    platforms: [
        .macOS(.v13),
        .iOS(.v16),
        .tvOS(.v16),
    ],
    products: [
        .library(name: "Cadb", targets: ["Cadb"]),
    ],
    targets: [
        .target(
            name: "CCadb",
            path: ".",
            exclude: [
                ".github",
                "AGENTS.md",
                "CMakeLists.txt",
                "LICENSE",
                "README.md",
                "bindings",
                "cmake",
                "docs",
                "examples",
                "prototypes",
                "tests",
                "tools",
                "web",
                "src/cadb_app_metadata_helper_dex.h",
                "src/cadb_internal.h",
                "src/cadb_net_winsock.c",
                "src/cadb_pairing.c",
            ],
            sources: [
                "src/cadb_types.c",
                "src/cadb_net.c",
                "src/cadb_net_posix.c",
                "src/cadb_adb_packet.c",
                "src/cadb_adb.c",
                "src/cadb_sync.c",
                "src/cadb_task.c",
                "src/cadb_discovery.c",
                "src/cadb_forward.c",
                "src/cadb_transfer.c",
            ],
            publicHeadersPath: "include",
            cSettings: [
                .define("CADB_STATIC"),
                .define("CADB_WITH_POSIX_NET", to: "1"),
            ]
        ),
        .target(
            name: "Cadb",
            dependencies: ["CCadb"],
            path: "bindings/swift/Sources/Cadb"
        ),
        .testTarget(
            name: "CadbTests",
            dependencies: ["Cadb"],
            path: "bindings/swift/Tests/CadbTests"
        ),
    ]
)
