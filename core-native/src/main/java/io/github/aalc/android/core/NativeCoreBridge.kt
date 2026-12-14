// AALC-Android — native core JNI bridge (RFC-001 §7).
//
// The Kotlin wrapper is intentionally tiny: it owns nothing but the library
// load and the five native entry points. The native side keeps the handle,
// the global ref to `callback` and all vision state.

package io.github.aalc.android.core

import java.nio.ByteBuffer

object NativeCoreBridge {
    init {
        System.loadLibrary("aalc_core")
    }

    /**
     * Creates a native core instance.
     *
     * @param resourceDir absolute path of the anchor/asset directory (may be "")
     * @param bridgeCallback callback that performs taps/swipes and receives
     *        state, log and error events
     * @return native handle, or 0 on failure
     */
    external fun nativeCreate(
        resourceDir: String,
        bridgeCallback: NativeDeviceBridgeCallback,
    ): Long

    /**
     * Starts the core loop.
     *
     * @param mode one of
     *   `"observe"` (match + log only), `"auto"` (real taps/swipes),
     *   `"daily_enkephalin_dry"` (plan AALC daily taps, never inject),
     *   `"daily_enkephalin_live"` (perform real AALC daily taps).
     *
     * The two daily modes delegate to [nativeStartTask] with the
     * `daily_enkephalin` pipeline, so every task pipeline is reachable from the
     * legacy entry point too.
     */
    external fun nativeStartLoop(handle: Long, mode: String): Boolean

    /**
     * Starts one executable task pipeline.
     *
     * @param taskId `daily_enkephalin` | `daily_enkephalin_dry` | `daily_exp` |
     *   `daily_thread` | `daily_rewards` | `mirror_dungeon` | `observe` |
     *   `auto` | `batch:<id1>,<id2>,...`
     * @param configJson the app's `AalcConfig` encoding; `""`/`"{}"` keeps every
     *   native default (`set_EXP_count`, `set_thread_count`, `set_mirror_count`,
     *   `hard_mirror`, `mirror_keyboard_navigation`, `tap_cooldown_ms`, ...)
     */
    external fun nativeStartTask(handle: Long, taskId: String, configJson: String): Boolean

    /** Stops the state machine and joins the native cadence ticker. */
    external fun nativeStopLoop(handle: Long)

    /**
     * Feeds one RGBA8888 frame.
     *
     * [rgbaBuffer] must be a direct [ByteBuffer]; the native side reads the
     * pixels zero-copy and never retains them after this call returns.
     * [stride] may be in pixels or bytes (both are accepted).
     */
    external fun nativePushFrame(
        handle: Long,
        rgbaBuffer: ByteBuffer,
        width: Int,
        height: Int,
        stride: Int,
        timestampMs: Long,
    ): Boolean

    /**
     * Scans the built-in AALC lobby / enkephalin / battle anchor set with real
     * OpenCV `TM_CCOEFF_NORMED` matching.
     *
     * Returns a JSON summary (`ok`, `matched_count`, `results[]` with per-template
     * scores/taps/latency, `top[]`) or `{"ok":false,"error":"..."}`.
     */
    external fun nativeScanAnchors(
        handle: Long,
        rgbaBuffer: ByteBuffer,
        width: Int,
        height: Int,
        stride: Int,
    ): String

    /**
     * Runs real RapidOCR (PP-OCRv4 DBNet + CRNN) over one ROI.
     *
     * `roiW <= 0 || roiH <= 0` OCRs the whole frame. Returns JSON with
     * `det_ms`/`rec_ms`/`total_ms`, `box_count` and `lines[].text`.
     */
    external fun nativeRunOcr(
        handle: Long,
        rgbaBuffer: ByteBuffer,
        width: Int,
        height: Int,
        stride: Int,
        roiX: Int,
        roiY: Int,
        roiW: Int,
        roiH: Int,
    ): String

    /**
     * One inference pass of AALC's Mirror Dungeon map node detector (`best.onnx`,
     * input 1x3x544x960). Returns `{"ok":true,"infer_ms":...,"detections":N}`.
     */
    external fun nativeBenchmarkNodeDetector(
        handle: Long,
        rgbaBuffer: ByteBuffer,
        width: Int,
        height: Int,
        stride: Int,
    ): String

    /**
     * Drops the `best.onnx` ONNX Runtime session and its memory arena.
     *
     * The Mirror Dungeon map page is the only consumer, so the task runner
     * releases it when it leaves the map. Returns true when a session was
     * actually resident. Keeps the daemon's RSS under the 250 MB ceiling.
     */
    external fun nativeReleaseNodeDetector(handle: Long): Boolean

    /** Releases the native handle. Safe to call once; the handle is invalid after. */
    external fun nativeDestroy(handle: Long)
}
