// AALC-Android — :core-native module build (RFC-001 §3, §7).
//
// Prepares the C++20 JNI library for the daemon/app. Toolchain contract:
//   * CMake 3.22.1, C++20
//   * arm64-v8a + x86_64 only (matches aalc.abis in gradle.properties)
//   * the same CMakeLists.txt also builds a host smoke demo + CTest suite
//
// Native vision stack (real, not stubs):
//   * org.opencv:opencv:4.10.0          AAR with Prefab module `opencv_java4`
//                                       -> find_package(opencv_java4 CONFIG)
//                                       -> AALC_WITH_OPENCV (anchor matching)
//   * com.microsoft.onnxruntime:...     AAR ships headers/ + jni/<abi>/libonnxruntime.so
//                                       but *no* Prefab metadata, so
//                                       `prepareOrtNative` unpacks the AAR into
//                                       build/ort-native/{include,lib/<abi>} and
//                                       CMake links it -> AALC_WITH_ONNXRUNTIME
//
// Host verification (no Android SDK required):
//   cmake -S core-native -B core-native/build -G Ninja \
//         -DCMAKE_CXX_COMPILER=<g++> -DCMAKE_BUILD_TYPE=Release
//   cmake --build core-native/build
//   ctest --test-dir core-native/build --output-on-failure

import java.io.File
import java.io.FileOutputStream
import java.io.InputStream
import java.io.OutputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipFile

plugins {
    alias(libs.plugins.android.library)
    alias(libs.plugins.kotlin.android)
}

// ---------------------------------------------------------------------------
// ONNX Runtime Mobile: unpack the AAR into a header/lib prefix CMake can use.
// ---------------------------------------------------------------------------
val onnxRuntimeAar: Configuration by configurations.creating {
    isCanBeConsumed = false
    isCanBeResolved = true
    // The AAR is the artifact we care about; nothing else is needed.
    isTransitive = false
}

val ortNativeDir = layout.buildDirectory.dir("ort-native")

/// Streams one AAR entry to `target` (explicit java.io types keep the Kotlin
/// DSL compiler from guessing).
fun copyEntry(zip: ZipFile, entry: ZipEntry, target: File) {
    val input: InputStream = zip.getInputStream(entry)
    try {
        val output: OutputStream = FileOutputStream(target)
        try {
            input.copyTo(output)
        } finally {
            output.close()
        }
    } finally {
        input.close()
    }
}

val prepareOrtNative = tasks.register("prepareOrtNative") {
    group = "build"
    description = "Unpacks ONNX Runtime Mobile headers + per-ABI .so for CMake"
    inputs.files(onnxRuntimeAar).withPropertyName("onnxRuntimeAar")
    outputs.dir(ortNativeDir)

    doLast {
        val outputRoot = ortNativeDir.get().asFile
        outputRoot.deleteRecursively()
        outputRoot.mkdirs()

        val aar = onnxRuntimeAar.files.firstOrNull { it.name.endsWith(".aar") }
            ?: throw GradleException(
                "onnxruntime-android AAR was not resolved (check the version catalog)",
            )

        val includeDir = outputRoot.resolve("include").apply { mkdirs() }
        val zip = ZipFile(aar)
        try {
            // 1. headers/ -> include/   (CMake needs onnxruntime_cxx_api.h)
            val headerEntries = zip.entries()
            while (headerEntries.hasMoreElements()) {
                val entry = headerEntries.nextElement()
                if (entry.isDirectory) continue
                val name: String = entry.name
                if (!name.startsWith("headers/")) continue
                val relative: String = name.removePrefix("headers/")
                if (relative.isEmpty()) continue
                val target = File(includeDir, relative)
                target.parentFile?.mkdirs()
                copyEntry(zip, entry, target)
            }
            // 2. jni/<abi>/libonnxruntime.so -> lib/<abi>/libonnxruntime.so
            val libraryEntries = zip.entries()
            while (libraryEntries.hasMoreElements()) {
                val entry = libraryEntries.nextElement()
                if (entry.isDirectory) continue
                val name: String = entry.name
                if (!name.startsWith("jni/")) continue
                if (!name.endsWith("/libonnxruntime.so")) continue
                val parts = name.split("/")
                if (parts.size < 3) continue
                val abi: String = parts[1]
                val target = File(File(outputRoot, "lib"), abi)
                    .resolve("libonnxruntime.so")
                target.parentFile?.mkdirs()
                copyEntry(zip, entry, target)
            }
        } finally {
            zip.close()
        }
        logger.lifecycle(
            "AALC: ONNX Runtime Mobile unpacked from ${aar.name} -> ${outputRoot.path}",
        )
    }
}

// CMake configure/build runs before (and independently of) the AAR is unpacked
// unless we wire the order explicitly.
tasks.configureEach {
    if (name.startsWith("configureCMake") ||
        name.startsWith("buildCMake") ||
        name.startsWith("externalNativeBuild")
    ) {
        dependsOn(prepareOrtNative)
    }
}

android {
    namespace = "io.github.aalc.android.core"

    // Pinned to the installed NDK (r27) so AGP does not fetch another toolchain.
    ndkVersion = "27.0.12077973"

    defaultConfig {
        // The target device is the vivo V2338A (Android 15 / API 35, arm64).
        // x86_64 is intentionally dropped: OpenCV 4.10 ships a 55 MB
        // libopencv_java4.so per ABI, so a two-ABI debug APK is ~230 MB and
        // needlessly slow to push over adb. Add x86_64 back when emulator runs
        // are needed (`abiFilters += listOf("arm64-v8a", "x86_64")`).
        ndk {
            abiFilters += listOf("arm64-v8a")
        }

        externalNativeBuild {
            cmake {
                arguments += listOf(
                    "-DANDROID_STL=c++_shared",
                    "-DAALC_BUILD_TESTS=OFF",
                    // Prefab (OpenCV) + unpacked ORT prefix (ONNX Runtime Mobile).
                    "-DAALC_ONNXRUNTIME_DIR=${ortNativeDir.get().asFile.absolutePath}",
                )
                cppFlags += listOf("-Wall", "-Wextra", "-fno-omit-frame-pointer")
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildFeatures {
        buildConfig = true
        // Consumes the OpenCV AAR's `opencv_java4` prefab module.
        prefab = true
    }

    compileOptions {
        // Root build script already pins 17; repeated here so the module builds
        // even when opened standalone in Android Studio.
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    packaging {
        jniLibs {
            // OpenCV ships its own libc++_shared.so next to libopencv_java4.so and
            // the NDK supplies the same file for libaalc_core.so. Keep one copy.
            pickFirsts += "**/libc++_shared.so"
            // Keep symbols for the crash breadcrumb pipeline until the release
            // packaging step strips them.
            keepDebugSymbols += "**/*.so"
        }
    }
}

dependencies {
    // Real OpenCV 4 (Prefab: opencv_java4::opencv_java4) and the .so that ships it.
    implementation(libs.opencv)

    // Real ONNX Runtime Mobile: this AAR puts libonnxruntime.so on the APK
    // classpath, and prepareOrtNative exposes the matching headers for CMake.
    implementation(libs.onnxruntime.android)
    onnxRuntimeAar(libs.onnxruntime.android)
}
