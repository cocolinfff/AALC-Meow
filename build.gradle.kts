// AALC-Android — root build script (RFC-001).
// Shared Android/Kotlin configuration lives here so the four modules stay consistent.
// Modules apply their own plugins; this root script only configures them.

plugins {
    alias(libs.plugins.android.application) apply false
    alias(libs.plugins.android.library) apply false
    alias(libs.plugins.kotlin.android) apply false
    alias(libs.plugins.kotlin.compose) apply false
    alias(libs.plugins.kotlin.serialization) apply false
}

// Keep coordinates identical for every published/consumed artifact.
allprojects {
    group = "io.aalc"
    version = providers.gradleProperty("aalc.versionName").getOrElse("0.1.0")
}

// ---------------------------------------------------------------------------
// Shared Android configuration.
//
// Applied through plugin callbacks instead of `subprojects { android { ... } }`
// so that non-Android modules (if any are added later) keep working.
// ---------------------------------------------------------------------------
val jvmTargetVersion = JavaVersion.VERSION_17
val androidCompileSdk = libs.versions.compileSdk.get().toInt()
val androidMinSdk = libs.versions.minSdk.get().toInt()
val androidTargetSdk = libs.versions.targetSdk.get().toInt()
// Pin the already-installed build-tools instead of letting AGP download 34.0.0.
val androidBuildToolsVersion = libs.versions.buildTools.get()

subprojects {
    plugins.withId("com.android.library") {
        extensions.configure<com.android.build.api.dsl.LibraryExtension> {
            compileSdk = androidCompileSdk
            buildToolsVersion = androidBuildToolsVersion

            defaultConfig {
                minSdk = androidMinSdk
                testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
            }

            compileOptions {
                sourceCompatibility = jvmTargetVersion
                targetCompatibility = jvmTargetVersion
            }

            buildFeatures {
                buildConfig = true
            }
        }
    }

    plugins.withId("com.android.application") {
        extensions.configure<com.android.build.api.dsl.ApplicationExtension> {
            compileSdk = androidCompileSdk
            buildToolsVersion = androidBuildToolsVersion

            defaultConfig {
                minSdk = androidMinSdk
                targetSdk = androidTargetSdk
                testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
            }

            compileOptions {
                sourceCompatibility = jvmTargetVersion
                targetCompatibility = jvmTargetVersion
            }

            buildFeatures {
                buildConfig = true
            }
        }
    }

    plugins.withId("org.jetbrains.kotlin.android") {
        extensions.configure<org.jetbrains.kotlin.gradle.dsl.KotlinAndroidProjectExtension> {
            compilerOptions {
                jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17)
                allWarningsAsErrors.set(false)
                freeCompilerArgs.addAll("-Xjvm-default=all", "-Xexpect-actual-classes")
            }
        }
    }

    tasks.withType<JavaCompile>().configureEach {
        options.encoding = "UTF-8"
    }

    tasks.withType<Test>().configureEach {
        useJUnit()
        testLogging {
            events("passed", "skipped", "failed")
            exceptionFormat = org.gradle.api.tasks.testing.logging.TestExceptionFormat.FULL
        }
    }

    tasks.withType<org.jetbrains.kotlin.gradle.tasks.KotlinCompile>().configureEach {
        compilerOptions {
            jvmTarget.set(org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17)
        }
    }
}

// Convenience task used by CI to prove the build is configurable.
tasks.register("printProjectGraph") {
    group = "help"
    description = "Prints the configured project graph for CI diagnostics."
    doLast {
        println("rootProject=${rootProject.name} version=${rootProject.version}")
        rootProject.allprojects.forEach { println("project=${it.path} dir=${it.projectDir.name}") }
    }
}
