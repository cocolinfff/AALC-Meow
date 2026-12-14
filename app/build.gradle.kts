import java.io.File
import java.security.MessageDigest
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

// AALC-Android — :app minimal debug harness (M1/M2 vertical slice).
// This module is intentionally thin: it only drives :ipc-protocol / :daemon over AIDL.
// Shared Android configuration (SDK levels, Java 17, buildConfig) comes from the root script.

plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.android)
    alias(libs.plugins.kotlin.compose)
}

android {
    namespace = "io.github.aalc.android.app"

    defaultConfig {
        applicationId = "io.github.aalc.android"
        versionCode = providers.gradleProperty("aalc.versionCode").getOrElse("1").toInt()
        versionName = providers.gradleProperty("aalc.versionName").getOrElse("0.1.0")
    }

    buildFeatures {
        compose = true
    }

    androidResources {
        noCompress += listOf("zip")
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            isShrinkResources = false
        }
    }

    packaging {
        jniLibs {
            // OpenCV ships its own libc++_shared.so from the AAR jni/ folder and
            // the NDK contributes the same file for libaalc_core.so: keep one.
            // Arm64 only: the AAR copy and the NDK copy of libc++_shared.so are
            // the same soname, so keep exactly one of them.
            pickFirsts += "lib/arm64-v8a/libc++_shared.so"
            // The OpenCV + ONNX Runtime AARs carry all four ABIs (~90 MB of
            // non-arm64 native code). This debug APK targets the arm64 phone,
            // so keep lib/arm64-v8a/ only and leave app-debug.apk installable.
            excludes += listOf(
                "lib/armeabi-v7a/**",
                "lib/x86/**",
                "lib/x86_64/**",
                // pickFirsts runs before these excludes and seeds one
                // libc++_shared.so per ABI: drop the three non-arm64 copies.
                "lib/armeabi-v7a/libc++_shared.so",
                "lib/x86/libc++_shared.so",
                "lib/x86_64/libc++_shared.so",
            )
        }
    }

    sourceSets["main"].assets.srcDir(layout.buildDirectory.dir("generated/aalcAssets"))
}

val aalcBuildAssetsDir = rootProject.file("build-assets")
val aalcGeneratedAssetsDir = layout.buildDirectory.dir("generated/aalcAssets")

val packageAalcBundle by tasks.registering {
    description = "Packages runtime assets, models, ui, and meta.json into aalc_bundle.zip + sha256."
    inputs.files(fileTree(aalcBuildAssetsDir) {
        include("assets/**", "models/**", "ui/**", "meta.json")
    })
    outputs.dir(aalcGeneratedAssetsDir)

    doLast {
        val outDir = aalcGeneratedAssetsDir.get().asFile
        outDir.mkdirs()
        val zipFile = File(outDir, "aalc_bundle.zip")
        val shaFile = File(outDir, "aalc_bundle.sha256")

        if (!aalcBuildAssetsDir.exists()) {
            logger.warn("AALC build-assets directory not found at ${aalcBuildAssetsDir.absolutePath}; skipping bundle.")
            return@doLast
        }

        val allowedTop = setOf("assets", "models", "ui")
        val filesToPack = aalcBuildAssetsDir.walkTopDown()
            .filter { it.isFile }
            .map { file ->
                val rel = file.relativeTo(aalcBuildAssetsDir).path.replace('\\', '/')
                rel to file
            }
            .filter { (rel, _) ->
                rel == "meta.json" || allowedTop.any { top -> rel.startsWith("$top/") }
            }
            .sortedBy { it.first }
            .toList()

        ZipOutputStream(zipFile.outputStream().buffered()).use { zos ->
            val buf = ByteArray(64 * 1024)
            for ((relPath, srcFile) in filesToPack) {
                val entry = ZipEntry(relPath).apply { time = 0L }
                zos.putNextEntry(entry)
                srcFile.inputStream().buffered().use { input ->
                    while (true) {
                        val read = input.read(buf)
                        if (read <= 0) break
                        zos.write(buf, 0, read)
                    }
                }
                zos.closeEntry()
            }
        }

        val digest = MessageDigest.getInstance("SHA-256")
        val buf = ByteArray(64 * 1024)
        zipFile.inputStream().buffered().use { input ->
            while (true) {
                val read = input.read(buf)
                if (read <= 0) break
                digest.update(buf, 0, read)
            }
        }
        val shaHex = digest.digest().joinToString("") { "%02x".format(it) }
        shaFile.writeText("$shaHex\n")

        logger.lifecycle(
            "Packaged aalc_bundle.zip: ${filesToPack.size} files, ${zipFile.length()} bytes, sha256=$shaHex",
        )
    }
}

tasks.named("preBuild") {
    dependsOn(packageAalcBundle)
}

tasks.matching { it.name.startsWith("merge") && it.name.endsWith("Assets") }.configureEach {
    dependsOn(packageAalcBundle)
}

dependencies {
    // Daemon protocol + the Shizuku user service live in sibling modules.
    implementation(project(":ipc-protocol"))
    implementation(project(":daemon"))

    implementation(libs.androidx.core.ktx)
    implementation(libs.androidx.lifecycle.runtime.ktx)
    implementation(libs.androidx.activity.compose)

    implementation(platform(libs.androidx.compose.bom))
    implementation(libs.androidx.compose.ui)
    implementation(libs.androidx.compose.ui.graphics)
    implementation(libs.androidx.compose.ui.tooling.preview)
    implementation(libs.androidx.compose.material3)
    implementation(libs.androidx.compose.material.icons.extended)

    implementation(libs.kotlinx.coroutines.android)

    // Privileged execution: Shizuku client + provider (Shizuku-only MVP).
    implementation(libs.shizuku.api)
    implementation(libs.shizuku.provider)

    debugImplementation(libs.androidx.compose.ui.tooling)
}
