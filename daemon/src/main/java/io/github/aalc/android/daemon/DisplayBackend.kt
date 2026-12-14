package io.github.aalc.android.daemon

import android.content.AttributionSource
import android.content.Context
import android.content.ContextWrapper
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Process
import android.util.Log
import android.view.Surface

/**
 * Virtual display factory for Android 11–15 (Shizuku shell UID 2000).
 *
 * Only the public [DisplayManager] path is used: a capture-only SurfaceControl
 * display has no logical display id, and without an id neither `am start
 * --display` nor touch injection can target it. So if every flag combination
 * is rejected, this returns `null` and the daemon refuses to report
 * `DISPLAY_READY`.
 *
 * Android 14/15 adds `VIRTUAL_DISPLAY_FLAG_TRUSTED` (1 shl 10), whose
 * `ADD_TRUSTED_DISPLAY` permission the shell UID does *not* necessarily hold.
 * The trusted variant is attempted first and then gracefully retried without
 * it on SecurityException; the exact working flag mask is logged.
 */
class DisplayBackend(private val context: Context?) {

    class VirtualDisplayHandle(
        val displayId: Int,
        val width: Int,
        val height: Int,
        val surface: Surface,
        private val releaser: () -> Unit,
    ) {
        fun release() {
            try {
                releaser()
            } catch (t: Throwable) {
                Log.w(TAG, "virtual display release failed", t)
            }
        }
    }

    fun createVirtualDisplay(
        name: String,
        width: Int,
        height: Int,
        dpi: Int,
        surface: Surface,
    ): VirtualDisplayHandle? {
        HiddenApiHelper.ensureBypassed()
        if (width <= 0 || height <= 0) return null

        val displayManager = resolveDisplayManager()
        if (displayManager == null) {
            Log.e(TAG, "DisplayManager unavailable; cannot create a virtual display")
            return null
        }

        for (flags in flagCandidates()) {
            val handle = tryCreate(displayManager, name, width, height, dpi, surface, flags)
            if (handle != null) return handle
        }

        Log.e(
            TAG,
            "all virtual display flag candidates were rejected " +
                "(sdk=${Build.VERSION.SDK_INT} uid=${android.os.Process.myUid()})",
        )
        return null
    }

    private fun tryCreate(
        displayManager: DisplayManager,
        name: String,
        width: Int,
        height: Int,
        dpi: Int,
        surface: Surface,
        flags: Int,
    ): VirtualDisplayHandle? {
        return try {
            val virtualDisplay = displayManager.createVirtualDisplay(
                name,
                width,
                height,
                dpi,
                surface,
                flags,
            )
            if (virtualDisplay == null) {
                Log.w(TAG, "createVirtualDisplay flags=0x${flags.toString(16)} returned null")
                return null
            }

            val display = virtualDisplay.display
            val displayId = display?.displayId ?: -1
            if (display == null || displayId < 0) {
                Log.w(
                    TAG,
                    "createVirtualDisplay flags=0x${flags.toString(16)} " +
                        "produced no logical display (id=$displayId); releasing",
                )
                runCatching { virtualDisplay.release() }
                return null
            }

            Log.i(
                TAG,
                "VirtualDisplay ready id=$displayId ${width}x$height@$dpi " +
                    "flags=0x${flags.toString(16)} (${describeFlags(flags)}) " +
                    "sdk=${Build.VERSION.SDK_INT}",
            )
            VirtualDisplayHandle(displayId, width, height, surface) {
                virtualDisplay.release()
            }
        } catch (e: SecurityException) {
            Log.w(
                TAG,
                "createVirtualDisplay flags=0x${flags.toString(16)} denied: " +
                    "${e.javaClass.simpleName}: ${e.message}",
            )
            null
        } catch (t: Throwable) {
            Log.w(TAG, "createVirtualDisplay flags=0x${flags.toString(16)} rejected", t)
            null
        }
    }

    /**
     * When running inside a Shizuku UserService (shell UID 2000), the Context
     * provided by Shizuku reports the app's package name (`io.github.aalc.android`),
     * while `DisplayManagerService` validates `packageName` against
     * `Binder.getCallingUid()`. Wrapping the base Context so `getPackageName()`,
     * `getOpPackageName()` and `getAttributionSource()` report `com.android.shell`
     * (the same trick scrcpy's FakeContext uses) satisfies Android 11–15's UID check.
     */
    private class ShellContextWrapper(base: Context) : ContextWrapper(base) {
        override fun getPackageName(): String = SHELL_PACKAGE_NAME
        override fun getOpPackageName(): String = SHELL_PACKAGE_NAME
        override fun getApplicationContext(): Context = this
        override fun getAttributionSource(): AttributionSource {
            return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                AttributionSource.Builder(Process.myUid())
                    .setPackageName(SHELL_PACKAGE_NAME)
                    .build()
            } else {
                super.getAttributionSource()
            }
        }
    }

    private fun resolveDisplayManager(): DisplayManager? {
        val baseContexts = listOfNotNull(context, systemContextOrNull())
        val isShellUid = Process.myUid() == Process.SHELL_UID

        if (isShellUid) {
            for (base in baseContexts) {
                try {
                    val shellContext = ShellContextWrapper(base)
                    val ctor = DisplayManager::class.java.getDeclaredConstructor(Context::class.java)
                    ctor.isAccessible = true
                    val dm = ctor.newInstance(shellContext)
                    Log.i(TAG, "DisplayManager constructed with ShellContextWrapper (pkg=$SHELL_PACKAGE_NAME)")
                    return dm
                } catch (t: Throwable) {
                    Log.w(TAG, "DisplayManager(ShellContextWrapper) failed", t)
                }
            }
        }

        for (host in baseContexts) {
            try {
                host.getSystemService(DisplayManager::class.java)?.let { return it }
            } catch (t: Throwable) {
                Log.w(TAG, "getSystemService(DisplayManager) failed", t)
            }
            try {
                val ctor = DisplayManager::class.java.getDeclaredConstructor(Context::class.java)
                ctor.isAccessible = true
                return ctor.newInstance(host)
            } catch (t: Throwable) {
                Log.w(TAG, "hidden DisplayManager(Context) failed", t)
            }
        }
        return null
    }

    private fun systemContextOrNull(): Context? {
        return try {
            val activityThread = Class.forName("android.app.ActivityThread")
            val current = activityThread
                .getDeclaredMethod("currentActivityThread")
                .apply { isAccessible = true }
                .invoke(null)
            val getSystemContext = activityThread
                .getDeclaredMethod("getSystemContext")
                .apply { isAccessible = true }
            getSystemContext.invoke(current) as? Context
        } catch (t: Throwable) {
            Log.w(TAG, "system context unavailable", t)
            null
        }
    }

    /**
     * Trusted-first, then the shell-safe variants. Each candidate is tried in
     * isolation so a denied flag mask never hides a working one.
     *
     * `OWN_CONTENT_ONLY` restricts the display to the *creating* uid's content,
     * which the shell-owned display cannot offer to a third-party game, so the
     * ladder also contains variants without it (any app content is allowed).
     */
    private fun flagCandidates(): List<Int> {
        val minimal = FLAG_PUBLIC or FLAG_OWN_CONTENT_ONLY or FLAG_SUPPORTS_TOUCH
        val candidates = mutableListOf<Int>()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            candidates += trustedFlags(withOwnDisplayGroup = true)
            candidates += trustedFlags(withOwnDisplayGroup = false, ownContentOnly = false)
        }
        candidates += minimal
        candidates += FLAG_PUBLIC or FLAG_OWN_CONTENT_ONLY
        candidates += FLAG_PUBLIC or FLAG_SUPPORTS_TOUCH
        candidates += FLAG_PUBLIC or FLAG_PRESENTATION or FLAG_SUPPORTS_TOUCH
        candidates += FLAG_PUBLIC
        return candidates.distinct()
    }

    private fun trustedFlags(withOwnDisplayGroup: Boolean, ownContentOnly: Boolean = true): Int {
        // Keep the display fixed at the requested 1280×720 orientation; no
        // ROTATES_WITH_CONTENT, otherwise the game's orientation changes would
        // invalidate the fixed capture/coordinate space.
        var flags = FLAG_PUBLIC or FLAG_SUPPORTS_TOUCH or FLAG_TRUSTED
        if (ownContentOnly) {
            flags = flags or FLAG_OWN_CONTENT_ONLY
        }
        if (withOwnDisplayGroup) {
            flags = flags or FLAG_OWN_DISPLAY_GROUP or FLAG_ALWAYS_UNLOCKED or
                FLAG_TOUCH_FEEDBACK_DISABLED
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                flags = flags or FLAG_OWN_FOCUS
            }
        }
        return flags
    }

    private fun describeFlags(flags: Int): String {
        val names = mutableListOf<String>()
        if (flags and FLAG_TRUSTED != 0) names += "TRUSTED"
        if (flags and FLAG_PUBLIC != 0) names += "PUBLIC"
        if (flags and FLAG_PRESENTATION != 0) names += "PRESENTATION"
        if (flags and FLAG_OWN_CONTENT_ONLY != 0) names += "OWN_CONTENT_ONLY"
        if (flags and FLAG_SUPPORTS_TOUCH != 0) names += "SUPPORTS_TOUCH"
        if (flags and FLAG_OWN_DISPLAY_GROUP != 0) names += "OWN_DISPLAY_GROUP"
        if (flags and FLAG_ALWAYS_UNLOCKED != 0) names += "ALWAYS_UNLOCKED"
        if (flags and FLAG_TOUCH_FEEDBACK_DISABLED != 0) names += "TOUCH_FEEDBACK_DISABLED"
        if (flags and FLAG_OWN_FOCUS != 0) names += "OWN_FOCUS"
        return names.joinToString("|")
    }

    companion object {
        private const val TAG = "AalcDisplay"
        private const val SHELL_PACKAGE_NAME = "com.android.shell"

        // android.hardware.display.DisplayManager VIRTUAL_DISPLAY_FLAG_* values.
        private const val FLAG_PUBLIC = 1 shl 0
        private const val FLAG_PRESENTATION = 1 shl 1
        private const val FLAG_OWN_CONTENT_ONLY = 1 shl 3
        private const val FLAG_SUPPORTS_TOUCH = 1 shl 6
        private const val FLAG_TRUSTED = 1 shl 10
        private const val FLAG_OWN_DISPLAY_GROUP = 1 shl 11
        private const val FLAG_ALWAYS_UNLOCKED = 1 shl 12
        private const val FLAG_TOUCH_FEEDBACK_DISABLED = 1 shl 13
        private const val FLAG_OWN_FOCUS = 1 shl 14
    }
}
