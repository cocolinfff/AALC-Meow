package io.github.aalc.android.daemon

import android.content.Context
import android.os.SystemClock
import android.util.Log
import android.view.InputDevice
import android.view.InputEvent
import android.view.KeyEvent
import android.view.MotionEvent
import java.lang.reflect.Method
import java.util.concurrent.Callable
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.TimeUnit
import kotlin.random.Random

/**
 * Inject touch gestures into a specific logical display.
 *
 * InputManager is a hidden API and is only reachable from the privileged shell
 * (Shizuku) process (after [HiddenApiHelper.ensureBypassed]).
 *
 * Design guarantees:
 *  - **Single-threaded**: every gesture (native core callback *and* debug tap)
 *    runs on one dedicated executor, so down/move/up sequences never interleave.
 *    The call blocks until the gesture finished and returns its real result.
 *  - **Clamped**: all coordinates are clamped into the virtual display bounds.
 *  - **Jitter is opt-in**: the C++ core already applies ±3..5 px jitter, so it
 *    passes `applyJitter = false`; debug taps from the preview must land exactly
 *    where the user clicked, so they pass `applyJitter = false` as well.
 *  - **Keys**: [injectKeyEvent] feeds the same executor and the same
 *    `InputManager.injectInputEvent` path used by AALC's hotkeys (P / Enter /
 *    Esc), so a key press can never interleave with a running swipe.
 */
class InputInjector(context: Context? = null) {
    init {
        // Reflection below inspects hidden InputManager members, so lift the
        // non-SDK restrictions before touching any of them.
        HiddenApiHelper.ensureBypassed()
    }

    private val inputManager: Any? =
        runCatching { context?.getSystemService(Context.INPUT_SERVICE) }.getOrNull()
            ?: try {
                val clazz = Class.forName("android.hardware.input.InputManager")
                clazz.getDeclaredMethod("getInstance").apply { isAccessible = true }.invoke(null)
            } catch (t: Throwable) {
                Log.w(TAG, "InputManager unavailable", t)
                null
            }

    private val injectMethod: Method? = try {
        inputManager?.javaClass
            ?.getMethod("injectInputEvent", InputEvent::class.java, Int::class.javaPrimitiveType)
    } catch (t: Throwable) {
        Log.w(TAG, "injectInputEvent unavailable", t)
        null
    }

    private val setDisplayIdMethod: Method? = runCatching {
        try {
            InputEvent::class.java.getMethod("setDisplayId", Int::class.javaPrimitiveType)
        } catch (_: NoSuchMethodException) {
            MotionEvent::class.java.getMethod("setDisplayId", Int::class.javaPrimitiveType)
        }
    }.getOrNull()

    /** Serializes injection; gestures block their caller until they complete. */
    private val executor: ExecutorService =
        Executors.newSingleThreadExecutor { runnable ->
            Thread(runnable, "aalc-input").apply { isDaemon = true }
        }

    /** Virtual-display bounds used to clamp injected coordinates. */
    @Volatile
    private var displayWidth: Int = 0

    @Volatile
    private var displayHeight: Int = 0

    /** Called by the daemon whenever the virtual display is (re)created. */
    fun updateDisplayBounds(width: Int, height: Int) {
        displayWidth = width.coerceAtLeast(0)
        displayHeight = height.coerceAtLeast(0)
        Log.d(TAG, "display bounds updated to ${displayWidth}x$displayHeight")
    }

    fun tap(
        x: Int,
        y: Int,
        durationMs: Int,
        displayId: Int,
        applyJitter: Boolean = true,
    ): Boolean = runGesture("tap") {
        if (!isAvailable(displayId)) return@runGesture false
        val tapX = clampX(if (applyJitter) jitter(x) else x)
        val tapY = clampY(if (applyJitter) jitter(y) else y)

        val downTime = SystemClock.uptimeMillis()
        var ok = inject(
            MotionEvent.obtain(
                downTime,
                downTime,
                MotionEvent.ACTION_DOWN,
                tapX.toFloat(),
                tapY.toFloat(),
                0,
            ),
            displayId,
        )

        // Hold the pointer down for the requested duration (long press support).
        try {
            Thread.sleep(durationMs.coerceAtLeast(0).toLong())
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }

        if (!ok) {
            // Tap never landed: no move sequence to cancel, just report failure.
            return@runGesture false
        }

        ok = inject(
            MotionEvent.obtain(
                downTime,
                SystemClock.uptimeMillis(),
                MotionEvent.ACTION_UP,
                tapX.toFloat(),
                tapY.toFloat(),
                0,
            ),
            displayId,
        ) && ok
        ok
    }

    fun swipe(
        x1: Int,
        y1: Int,
        x2: Int,
        y2: Int,
        durationMs: Int,
        displayId: Int,
        applyJitter: Boolean = true,
    ): Boolean = runGesture("swipe") {
        if (!isAvailable(displayId)) return@runGesture false
        val startX = clampX(if (applyJitter) jitter(x1) else x1)
        val startY = clampY(if (applyJitter) jitter(y1) else y1)
        val endX = clampX(if (applyJitter) jitter(x2) else x2)
        val endY = clampY(if (applyJitter) jitter(y2) else y2)
        val downTime = SystemClock.uptimeMillis()

        var ok = inject(
            MotionEvent.obtain(
                downTime,
                downTime,
                MotionEvent.ACTION_DOWN,
                startX.toFloat(),
                startY.toFloat(),
                0,
            ),
            displayId,
        )
        if (!ok) return@runGesture false

        val steps = SWIPE_STEPS
        val stepDelayMs = (durationMs.coerceAtLeast(1).toLong() / steps).coerceAtLeast(1L)
        for (step in 1 until steps) {
            val progress = step.toFloat() / steps
            val moveX = startX + (endX - startX) * progress
            val moveY = startY + (endY - startY) * progress
            try {
                Thread.sleep(stepDelayMs)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
            if (!inject(
                    MotionEvent.obtain(
                        downTime,
                        SystemClock.uptimeMillis(),
                        MotionEvent.ACTION_MOVE,
                        moveX,
                        moveY,
                        0,
                    ),
                    displayId,
                )
            ) {
                // Mid-swipe failure: cancel the gesture so the target app does
                // not keep a dangling pointer-down state.
                cancel(displayId, downTime, moveX, moveY)
                return@runGesture false
            }
        }

        // Dwell on the final coordinate before lifting the pointer.
        //
        // Android's VelocityTracker keeps a rolling window of recent samples;
        // releasing straight out of the last interpolated step still reports
        // a non-zero release velocity and Unity's ScrollRect hands that to its
        // inertia simulation, so a map/team-list drag keeps FLINGING after the
        // gesture ended (the live-phone mirror map camera overshoot). A short
        // stationary ACTION_MOVE at (endX, endY) overwrites the velocity
        // samples with zero, so the release velocity is 0 and nothing coasts.
        val dwellMs = if (durationMs >= SWIPE_DWELL_THRESHOLD_MS) {
            SWIPE_END_DWELL_MS
        } else {
            SWIPE_SHORT_END_DWELL_MS
        }
        try {
            Thread.sleep(dwellMs)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        if (!inject(
                MotionEvent.obtain(
                    downTime,
                    SystemClock.uptimeMillis(),
                    MotionEvent.ACTION_MOVE,
                    endX.toFloat(),
                    endY.toFloat(),
                    0,
                ),
                displayId,
            )
        ) {
            cancel(displayId, downTime, endX.toFloat(), endY.toFloat())
            return@runGesture false
        }

        ok = inject(
            MotionEvent.obtain(
                downTime,
                SystemClock.uptimeMillis(),
                MotionEvent.ACTION_UP,
                endX.toFloat(),
                endY.toFloat(),
                0,
            ),
            displayId,
        ) && ok
        ok
    }

    /**
     * Injects one key press (KEYCODE_P / KEYCODE_ENTER / KEYCODE_ESCAPE, ...).
     *
     * AALC uses these as run-control hotkeys, so they must arrive on the same
     * serialised injection thread as taps/swipes: a key event that interleaves
     * with a swipe would look like a stuck pointer to the game.
     */
    fun injectKeyEvent(displayId: Int, keyCode: Int): Boolean = runGesture("key") {
        if (!isAvailable(displayId)) return@runGesture false
        if (keyCode <= 0) return@runGesture false

        val downTime = SystemClock.uptimeMillis()
        var ok = inject(
            KeyEvent(downTime, downTime, KeyEvent.ACTION_DOWN, keyCode, 0),
            displayId,
        )
        try {
            Thread.sleep(KEY_HOLD_MS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        ok = inject(
            KeyEvent(downTime, SystemClock.uptimeMillis(), KeyEvent.ACTION_UP, keyCode, 0),
            displayId,
        ) && ok
        ok
    }

    /** Releases the injection thread; the daemon calls this on teardown. */
    fun shutdown() {
        executor.shutdownNow()
        try {
            executor.awaitTermination(1, TimeUnit.SECONDS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    // ------------------------------------------------------------------
    // Internals
    // ------------------------------------------------------------------

    /**
     * Runs [gesture] on the single injection thread and waits for the real
     * result. Concurrent callers queue up instead of interleaving events.
     */
    private fun runGesture(name: String, gesture: () -> Boolean): Boolean {
        HiddenApiHelper.ensureBypassed()
        return try {
            executor.submit(Callable { gesture() }).get()
        } catch (e: RejectedExecutionException) {
            Log.w(TAG, "$name rejected: injection thread is shut down")
            false
        } catch (t: Throwable) {
            Log.w(TAG, "$name failed", t)
            false
        }
    }

    private fun cancel(displayId: Int, downTime: Long, x: Float, y: Float) {
        inject(
            MotionEvent.obtain(
                downTime,
                SystemClock.uptimeMillis(),
                MotionEvent.ACTION_CANCEL,
                x,
                y,
                0,
            ),
            displayId,
        )
    }

    private fun isAvailable(displayId: Int): Boolean =
        inputManager != null && injectMethod != null && displayId >= 0

    private fun inject(event: InputEvent, displayId: Int): Boolean {
        val manager = inputManager
        val method = injectMethod
        if (manager == null || method == null) {
            recycleEvent(event)
            return false
        }

        return try {
            when (event) {
                // Touch gestures must advertise a touchscreen source, key events
                // a keyboard source; a wrong source is silently dropped by the
                // input dispatcher.
                is MotionEvent -> event.source = InputDevice.SOURCE_TOUCHSCREEN
                is KeyEvent -> event.source = InputDevice.SOURCE_KEYBOARD
                else -> Unit
            }
            setDisplayIdMethod?.invoke(event, displayId)
            // A null/failed reflective read must never be mistaken for success.
            (method.invoke(manager, event, INJECT_MODE_ASYNC) as? Boolean) ?: false
        } catch (t: Throwable) {
            Log.w(TAG, "injectInputEvent failed display=$displayId", t)
            false
        } finally {
            recycleEvent(event)
        }
    }

    /**
     * MotionEvent owns a pooled instance that must be returned; InputEvent (the
     * common supertype `injectInputEvent` takes) has no recycle() of its own, and
     * modern SDKs no longer expose KeyEvent.recycle() at all.
     */
    private fun recycleEvent(event: InputEvent) {
        if (event is MotionEvent) event.recycle()
    }

    /** ±3..5 px jitter makes engine taps/swipes look human instead of pixel-perfect. */
    private fun jitter(value: Int): Int {
        val delta = Random.nextInt(MIN_JITTER, MAX_JITTER + 1)
        return if (Random.nextBoolean()) value + delta else value - delta
    }

    private fun clampX(value: Int): Int {
        val limit = displayWidth - 1
        return if (limit > 0) value.coerceIn(0, limit) else value.coerceAtLeast(0)
    }

    private fun clampY(value: Int): Int {
        val limit = displayHeight - 1
        return if (limit > 0) value.coerceIn(0, limit) else value.coerceAtLeast(0)
    }

    companion object {
        private const val TAG = "AalcInput"

        /** InputManager.INJECT_INPUT_EVENT_MODE_ASYNC. */
        private const val INJECT_MODE_ASYNC = 0

        /** Pointer/key hold time for a synthetic press (ms). */
        private const val KEY_HOLD_MS = 60L

        private const val SWIPE_STEPS = 12

        /**
         * A swipe at or above this gesture length is a *drag* (map camera,
         * team list): the pointer dwells longer before ACTION_UP so no release
         * velocity survives for Unity's ScrollRect inertia to fling with.
         */
        private const val SWIPE_DWELL_THRESHOLD_MS = 500

        /** Stationary tail for a long drag (ms). */
        private const val SWIPE_END_DWELL_MS = 80L

        /** Stationary tail for a short flick-like swipe (ms). */
        private const val SWIPE_SHORT_END_DWELL_MS = 60L

        private const val MIN_JITTER = 3
        private const val MAX_JITTER = 5
    }
}
