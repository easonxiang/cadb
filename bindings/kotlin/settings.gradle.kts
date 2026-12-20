// SPDX-License-Identifier: MIT
pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
}
dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        mavenCentral()
    }
}
rootProject.name = "cadb-kotlin"
include(":cadb-android")

gradle.buildFinished { buildResult: org.gradle.api.BuildResult ->
    val failure = buildResult.failure
    if (failure != null) {
        val msg = generateSequence(failure as Throwable?) { it.cause }
            .joinToString(" | ") { it.message ?: it.javaClass.name }
            .replace("%", "%25").replace("\n", "%0A").replace("\r", "%0D")
        println("::error title=KotlinBuild::" + msg.take(900))
    }
}
