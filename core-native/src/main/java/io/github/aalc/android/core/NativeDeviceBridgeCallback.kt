package io.github.aalc.android.core

/**
 * Callback implemented on the Android side and handed to [NativeCoreBridge].
 *
 * Every method is invoked on the native capture/ticker thread: implementations
 * must be thread-safe, fast and must never call back into the native core
 * synchronously.
 */
interface NativeDeviceBridgeCallback {
    /** Injects a tap and returns true when the request was accepted. */
    fun onTap(x: Int, y: Int, durationMs: Int): Boolean

    /** Injects a swipe and returns true when the request was accepted. */
    fun onSwipe(x1: Int, y1: Int, x2: Int, y2: Int, durationMs: Int): Boolean

    /**
     * Injects one key event onto the virtual display and returns true when the
     * request was accepted.
     *
     * The task pipelines use AALC's hotkeys directly instead of hunting for a
     * button: `KEYCODE_P = 44` (auto combat / win rate), `KEYCODE_ENTER = 66`,
     * `KEYCODE_ESCAPE = 111` (back out of a dialog), `KEYCODE_DPAD_UP = 19`
     * (Mirror Dungeon map cursor). Returning false is fine: the engine falls
     * back to its documented touch path.
     */
    fun onKeyEvent(keyCode: Int): Boolean

    /**
     * Asks the daemon to (re)launch [packageName] on the virtual display.
     *
     * The native stall-recovery ladder calls this when the game is no longer
     * foreground (crash / ANR kill / manual exit). Returning false (the default,
     * which keeps older implementations compiling) tells the core to stay on
     * its tap-only recovery path.
     */
    fun onLaunchGame(packageName: String): Boolean = false

    /** @param stateName one of IDLE, CHECK_GUARD, COMBAT_WINRATE, ... */
    fun onStateChanged(stateName: String, detail: String)

    /** @param level 0=trace 1=debug 2=info 3=warn 4=error */
    fun onLog(level: Int, tag: String, message: String)

    /** @param recoverable true when the engine will retry on its own */
    fun onError(code: Int, message: String, recoverable: Boolean)
}
