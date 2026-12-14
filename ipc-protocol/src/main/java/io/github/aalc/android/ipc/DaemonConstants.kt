package io.github.aalc.android.ipc

/**
 * Protocol-wide constants shared by both sides of the binder.
 *
 * The native core and all vision assets use a single 1280x720 coordinate
 * space so a template/ROI never depends on the physical phone's display.
 */
object DaemonConstants {
    const val LIMBUS_PACKAGE = "com.ProjectMoon.LimbusCompany"

    const val VIRTUAL_WIDTH = 1280
    const val VIRTUAL_HEIGHT = 720
    const val VIRTUAL_DPI = 240

    /**
     * Shared runtime asset root on the phone.
     *
     * The packaging script pushes `assets/anchors.json`, the `assets/sprites/`
     * tree and the `models/` ONNX graphs here and makes them world-readable, so
     * the Shizuku daemon (UID 2000) and the native core can load them without
     * root.
     */
    const val RESOURCE_DIR = "/data/local/tmp/aalc"
}
