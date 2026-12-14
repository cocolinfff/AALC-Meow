// AALC-Android — :daemon (RFC-001).
// Privileged process: VirtualDisplay, ImageReader capture, InputManager injection
// and the JNI bridge into :core-native.
// Runs as a Shizuku user service (shell UID 2000); there is no root path.

plugins {
    alias(libs.plugins.android.library)
    alias(libs.plugins.kotlin.android)
}

android {
    namespace = "io.github.aalc.android.daemon"
}

dependencies {
    implementation(project(":ipc-protocol"))
    implementation(project(":core-native"))

    implementation(libs.kotlinx.coroutines.android)

    // Privileged execution: hidden API bypass for the shell-UID daemon.
    implementation(libs.hiddenapibypass)
}
