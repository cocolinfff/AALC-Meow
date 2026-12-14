package io.github.aalc.android.daemon

import android.os.Build
import android.util.Log
import org.lsposed.hiddenapibypass.HiddenApiBypass

/**
 * Removes the non-SDK interface restrictions for the privileged daemon process.
 *
 * The daemon is launched as shell (Shizuku) or root (libsu), where the hidden
 * DisplayManager / SurfaceControl / InputManager APIs used below are the only
 * stable way to create a public virtual display and inject touch events.
 */
object HiddenApiHelper {
    private const val TAG = "AalcHiddenApi"

    @Volatile
    private var initialized = false

    fun ensureBypassed() {
        if (initialized) return
        synchronized(this) {
            if (initialized) return
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                try {
                    // Empty prefix exempts every hidden API for this process.
                    HiddenApiBypass.addHiddenApiExemptions("")
                } catch (t: Throwable) {
                    Log.w(TAG, "Hidden API bypass failed on API ${Build.VERSION.SDK_INT}", t)
                }
            }
            initialized = true
        }
    }
}
