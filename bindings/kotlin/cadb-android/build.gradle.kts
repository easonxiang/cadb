// SPDX-License-Identifier: MIT
plugins {
    id("com.android.library")
    id("org.jetbrains.kotlin.android")
    id("maven-publish")
    id("signing")
}

val cadbVersion: String = providers.gradleProperty("cadbVersion").get()

android {
    namespace = "com.weenas.cadb"
    compileSdk = 34
    ndkVersion = "26.3.11579264"

    defaultConfig {
        minSdk = 24
        consumerProguardFiles("consumer-rules.pro")
        externalNativeBuild {
            cmake {
                arguments += listOf(
                    "-DCADB_BUILD_TESTS=OFF",
                    "-DCADB_BUILD_EXAMPLES=OFF",
                    "-DCADB_ENABLE_INSTALL=OFF",
                    "-DCADB_BUILD_PAIRING=OFF",
                )
            }
        }
        ndk {
            abiFilters += listOf("armeabi-v7a", "arm64-v8a", "x86", "x86_64")
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    publishing {
        singleVariant("release") {
            withSourcesJar()
            withJavadocJar()
        }
    }
}

dependencies {
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.9.0")
    testImplementation("junit:junit:4.13.2")
}

// Maven Central publishing is configured but not active until the
// Central Portal account, com.weenas namespace verification, GPG key,
// and portal token are in place. Until then only publishToMavenLocal
// is used to verify the POM, sources/javadoc jars, and signing setup.
publishing {
    publications {
        register<MavenPublication>("release") {
            groupId = "com.weenas"
            artifactId = "cadb-android"
            version = cadbVersion
            afterEvaluate {
                from(components["release"])
            }
            pom {
                name.set("cadb-android")
                description.set(
                    "Kotlin/Android binding for cadb, a lightweight C11 " +
                        "client library for talking directly to adbd over TCP",
                )
                url.set("https://github.com/weenas/cadb")
                licenses {
                    license {
                        name.set("MIT License")
                        url.set("https://opensource.org/licenses/MIT")
                    }
                }
                developers {
                    developer {
                        id.set("easonxiang")
                        name.set("Xiang Dong")
                    }
                }
                scm {
                    connection.set("scm:git:git://github.com/weenas/cadb.git")
                    developerConnection.set(
                        "scm:git:ssh://github.com/weenas/cadb.git",
                    )
                    url.set("https://github.com/weenas/cadb")
                }
            }
        }
    }
}

signing {
    // Sign only when a key is provided (CI secrets); local builds and
    // publishToMavenLocal verification run unsigned.
    val signingKey = providers.environmentVariable("SIGNING_KEY").orNull
    val signingPassword =
        providers.environmentVariable("SIGNING_PASSWORD").orNull
    if (signingKey != null) {
        useInMemoryPgpKeys(signingKey, signingPassword)
        sign(publishing.publications["release"])
    }
}
