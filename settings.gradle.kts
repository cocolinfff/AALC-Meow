// AALC-Android — shared Gradle settings (RFC-001).
// Every worker must keep this module list, repository set and root project name stable.

pluginManagement {
    repositories {
        google {
            content {
                includeGroupByRegex("com\\.android.*")
                includeGroupByRegex("com\\.google.*")
                includeGroupByRegex("androidx.*")
            }
        }
        mavenCentral()
        gradlePluginPortal()
        // Shizuku artifacts are published on JitPack.
        maven("https://jitpack.io")
    }
}

dependencyResolutionManagement {
    // Modules must not declare their own repositories; everything resolves here.
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        mavenCentral()
        // Shizuku and other GitHub-hosted dependencies.
        maven("https://jitpack.io")
    }
}

rootProject.name = "aalc-android"

// Module graph (RFC-001 §3). Directory layout mirrors the module names exactly.
include(":ipc-protocol")
include(":core-native")
include(":daemon")
include(":app")
