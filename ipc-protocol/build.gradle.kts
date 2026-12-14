// AALC-Android — :ipc-protocol (RFC-001).
// Shared binder contract between :app and the privileged :daemon process.
// Only AIDL interfaces and tiny protocol constants live here.

plugins {
    alias(libs.plugins.android.library)
    alias(libs.plugins.kotlin.android)
}

android {
    namespace = "io.github.aalc.android.ipc"

    buildFeatures {
        aidl = true
    }
}
