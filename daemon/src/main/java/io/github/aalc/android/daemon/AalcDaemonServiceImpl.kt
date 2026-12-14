package io.github.aalc.android.daemon

import android.content.Context
import android.os.ParcelFileDescriptor
import android.os.PowerManager
import android.os.RemoteCallbackList
import android.os.RemoteException
import android.util.Log
import io.github.aalc.android.core.NativeCoreBridge
import io.github.aalc.android.core.NativeDeviceBridgeCallback
import io.github.aalc.android.ipc.DaemonConstants
import io.github.aalc.android.ipc.IAalcDaemonService
import io.github.aalc.android.ipc.IAalcEventCallback
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import org.json.JSONObject
import java.nio.ByteBuffer
import java.util.Locale

/**
 * The single binder implementation, hosted by [AalcShizukuUserService] inside
 * the Shizuku (shell UID 2000) user-service process.
 *
 * It owns the virtual display, the ImageReader capture loop and the native
 * core handle. AIDL methods are cheap control-plane calls; the capture loop
 * hands direct RGBA buffers to JNI without crossing Binder.
 */
open class AalcDaemonServiceImpl(
    private val context: Context?,
) : IAalcDaemonService.Stub() {

    private val callbacks = RemoteCallbackList<IAalcEventCallback>()
    private val broadcastLock = Any()

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val displayBackend = DisplayBackend(context)
    private val inputInjector = InputInjector(context)

    /** Serializes native JNI calls with handle destruction (capture thread vs stop). */
    private val nativeLock = Any()

    @Volatile
    private var frameCapturer: FrameCapturer? = null

    @Volatile
    private var displayHandle: DisplayBackend.VirtualDisplayHandle? = null

    @Volatile
    private var captureJob: Job? = null

    @Volatile
    private var runWakeLock: PowerManager.WakeLock? = null

    /**
     * Frame cadence of [startCaptureLoop], in milliseconds. Defaults to
     * [FRAME_INTERVAL_MS]; a task start may override it from the
     * `screenshot_interval` config key (clamped to [MIN_CAPTURE_INTERVAL_MS] ..
     * [MAX_CAPTURE_INTERVAL_MS]).
     */
    @Volatile
    private var captureIntervalMs: Long = FRAME_INTERVAL_MS

    @Volatile
    private var nativeHandle: Long = 0L

    /**
     * Separate native handle for the one-shot M2/M3 vision calls (anchor scan,
     * RapidOCR, node detector). Keeping it apart from [nativeHandle] means a
     * debug query never disturbs a running core loop, and the loaded ONNX
     * sessions stay warm between button presses.
     */
    @Volatile
    private var visionHandle: Long = 0L

    @Volatile
    private var visionResourceDir: String = ""

    /** Guards [visionHandle] creation/destruction and every one-shot native call. */
    private val visionLock = Any()

    @Volatile
    private var callbacksAlive = true

    private val bridgeCallback = object : NativeDeviceBridgeCallback {
        override fun onTap(x: Int, y: Int, durationMs: Int): Boolean {
            val displayId = currentDisplayId()
            if (displayId < 0) return false
            // Synchronous on the core ticker thread so the engine gets the
            // real injection result. The C++ engine already applies its own
            // ±3..5 px jitter, so daemon-side jitter is disabled here.
            return inputInjector.tap(x, y, durationMs, displayId, applyJitter = false)
        }

        override fun onSwipe(x1: Int, y1: Int, x2: Int, y2: Int, durationMs: Int): Boolean {
            val displayId = currentDisplayId()
            if (displayId < 0) return false
            return inputInjector.swipe(
                x1,
                y1,
                x2,
                y2,
                durationMs,
                displayId,
                applyJitter = false,
            )
        }

        /**
         * Key injection for AALC's hotkeys (`P=44`, `Enter=66`, `Esc=111`,
         * `DPAD_UP=19`). Returning false is expected on a build without key
         * injection: the native task runner then uses its touch fallback.
         */
        override fun onKeyEvent(keyCode: Int): Boolean {
            val displayId = currentDisplayId()
            if (displayId < 0 || keyCode <= 0) return false
            return inputInjector.injectKeyEvent(displayId, keyCode)
        }

        /**
         * Stall-recovery relaunch: the native ladder asks for the game to be
         * brought back to the foreground on the virtual display. A blank
         * package name means "the known game", i.e. Limbus Company.
         */
        override fun onLaunchGame(packageName: String): Boolean {
            val target = packageName.ifBlank { DaemonConstants.LIMBUS_PACKAGE }
            return launchGameOnDisplay(target)
        }

        override fun onStateChanged(stateName: String, detail: String) {
            notifyState(stateName, detail)
        }

        override fun onLog(level: Int, tag: String, message: String) {
            // Native LogLevel: 0=trace, 1=debug, 2=info, 3=warn, 4=error.
            val androidLevel = when (level) {
                0 -> Log.VERBOSE
                1 -> Log.DEBUG
                2 -> Log.INFO
                3 -> Log.WARN
                else -> Log.ERROR
            }
            notifyLog(androidLevel, tag, message, System.currentTimeMillis())
        }

        override fun onError(code: Int, message: String, recoverable: Boolean) {
            notifyError(code, message, recoverable)
        }
    }

    // ------------------------------------------------------------------
    // Display lifecycle
    // ------------------------------------------------------------------

    @Synchronized
    override fun initVirtualDisplay(width: Int, height: Int, dpi: Int): Boolean {
        val targetWidth = if (width > 0) width else DaemonConstants.VIRTUAL_WIDTH
        val targetHeight = if (height > 0) height else DaemonConstants.VIRTUAL_HEIGHT
        val targetDpi = if (dpi > 0) dpi else DaemonConstants.VIRTUAL_DPI

        releaseDisplay()

        val capturer = try {
            FrameCapturer(targetWidth, targetHeight)
        } catch (t: Throwable) {
            notifyError(ERROR_CAPTURE, "ImageReader init failed: ${t.message}", false)
            return false
        }

        val handle = try {
            displayBackend.createVirtualDisplay(
                "aalc-${targetWidth}x$targetHeight",
                targetWidth,
                targetHeight,
                targetDpi,
                capturer.surface,
            )
        } catch (t: Throwable) {
            Log.w(TAG, "virtual display creation failed", t)
            null
        }

        if (handle == null) {
            capturer.close()
            notifyError(ERROR_DISPLAY, "could not create ${targetWidth}x$targetHeight virtual display", false)
            return false
        }

        if (handle.displayId < 0) {
            // A capture-only SurfaceControl display has no logical display id:
            // apps cannot be launched on it and input cannot target it.
            handle.release()
            capturer.close()
            notifyError(
                ERROR_DISPLAY,
                "virtual display has no logical displayId (id=${handle.displayId}); " +
                    "refusing DISPLAY_READY",
                false,
            )
            return false
        }

        inputInjector.updateDisplayBounds(targetWidth, targetHeight)
        frameCapturer = capturer
        displayHandle = handle
        if (nativeHandle != 0L) {
            // Re-init while the native loop is already running: resume feeding it.
            startCaptureLoop()
        }
        notifyState(
            STATE_DISPLAY_READY,
            "displayId=${handle.displayId} ${targetWidth}x$targetHeight@$targetDpi",
        )
        notifyLog(Log.INFO, TAG, "virtual display ready id=${handle.displayId}")
        return true
    }

    override fun getVirtualDisplayId(): Int = currentDisplayId()

    // ------------------------------------------------------------------
    // App launch
    // ------------------------------------------------------------------

    override fun launchGameOnDisplay(packageName: String): Boolean {
        val displayId = currentDisplayId()
        if (displayId < 0) {
            notifyError(ERROR_DISPLAY, "no virtual display; call initVirtualDisplay first", false)
            return false
        }

        val safePackage = packageName.trim()
        if (!PACKAGE_NAME_PATTERN.matches(safePackage)) {
            notifyError(ERROR_LAUNCH, "invalid package name: $packageName", false)
            return false
        }

        val component = resolveLauncherComponent(safePackage)
        if (component == null) {
            notifyError(
                ERROR_LAUNCH,
                "no launcher activity resolved for $safePackage",
                false,
            )
            return false
        }

        return try {
            // Explicit component start on the virtual display. NEW_TASK keeps
            // the launch valid from the app_process (non-Activity) context.
            val command = "am start --display $displayId -n $component " +
                "-f 0x10000000 -a android.intent.action.MAIN " +
                "-c android.intent.category.LAUNCHER"
            val result = runShell(command)
            val output = result.output
            notifyLog(
                Log.INFO,
                TAG,
                "launch cmd: $command",
            )
            notifyLog(
                Log.INFO,
                TAG,
                "launch $safePackage on display $displayId exit=${result.exitCode} output=${output.trim()}",
            )

            val failed = output.contains("Error", ignoreCase = true) ||
                output.contains("Exception", ignoreCase = true) ||
                !output.contains("Starting:")
            if (result.exitCode != 0 || failed) {
                notifyError(
                    ERROR_LAUNCH,
                    "am start failed for $safePackage (exit=${result.exitCode}): ${output.trim()}",
                    true,
                )
                return false
            }
            true
        } catch (t: Throwable) {
            notifyError(ERROR_LAUNCH, "launch failed: ${t.message}", true)
            false
        }
    }

    /**
     * Resolves `<package>/<activity>` for [safePackage], preferring the
     * PackageManager (available in the Shizuku user service) and falling back
     * to `pm resolve-activity --brief`.
     */
    private fun resolveLauncherComponent(safePackage: String): String? {
        try {
            val intent = context?.packageManager?.getLaunchIntentForPackage(safePackage)
            val component = intent?.component?.flattenToShortString()
            if (component != null && COMPONENT_PATTERN.matches(component)) {
                notifyLog(Log.INFO, TAG, "resolved $safePackage via PackageManager: $component")
                return component
            }
        } catch (t: Throwable) {
            Log.w(TAG, "getLaunchIntentForPackage($safePackage) failed", t)
        }

        val output = runShell("pm resolve-activity --brief $safePackage").output
        notifyLog(Log.INFO, TAG, "pm resolve-activity --brief $safePackage -> ${output.trim()}")
        return output.lineSequence()
            .map(String::trim)
            .lastOrNull { line -> line.contains('/') && COMPONENT_PATTERN.matches(line) }
    }

    private class ShellResult(val exitCode: Int, val output: String)

    private fun runShell(command: String): ShellResult {
        val process = ProcessBuilder("/system/bin/sh", "-c", command)
            .redirectErrorStream(true)
            .start()
        val output = process.inputStream.bufferedReader().use { it.readText() }
        return ShellResult(process.waitFor(), output)
    }

    // ------------------------------------------------------------------
    // Debug capture
    // ------------------------------------------------------------------

    override fun captureSingleFramePng(): ByteArray? = frameCapturer?.capturePreviewJpeg()

    // ------------------------------------------------------------------
    // Touch smoke tests
    // ------------------------------------------------------------------

    override fun injectTestTap(x: Int, y: Int, durationMs: Int): Boolean {
        val displayId = currentDisplayId()
        if (displayId < 0) {
            notifyError(ERROR_INPUT, "no virtual display for tap", false)
            return false
        }
        // Debug tap from the preview: no daemon jitter, land exactly where the
        // user clicked (clamping still applies).
        return inputInjector.tap(x, y, durationMs, displayId, applyJitter = false)
    }

    override fun injectTestSwipe(x1: Int, y1: Int, x2: Int, y2: Int, durationMs: Int): Boolean {
        val displayId = currentDisplayId()
        if (displayId < 0) {
            notifyError(ERROR_INPUT, "no virtual display for swipe", false)
            return false
        }
        return inputInjector.swipe(x1, y1, x2, y2, durationMs, displayId, applyJitter = false)
    }

    override fun injectKeyEvent(keyCode: Int): Boolean {
        val displayId = currentDisplayId()
        if (displayId < 0) {
            notifyError(ERROR_INPUT, "no virtual display for key event", false)
            return false
        }
        val ok = inputInjector.injectKeyEvent(displayId, keyCode)
        notifyLog(
            Log.INFO,
            TAG,
            "injectKeyEvent($keyCode) display=$displayId -> $ok",
        )
        return ok
    }

    // ------------------------------------------------------------------
    // M2/M3 live vision: OpenCV anchors, RapidOCR (ONNX), MD node detector
    // ------------------------------------------------------------------

    override fun scanAalcAnchorsJson(resourceDir: String): String {
        synchronized(visionLock) {
            val handle = ensureVisionHandle(resourceDir)
                ?: return visionError("native vision handle creation failed")
            val frame = captureFrameCopy()
                ?: return visionError("no frame: create the virtual display first")
            return try {
                NativeCoreBridge.nativeScanAnchors(
                    handle,
                    frame.buffer,
                    frame.width,
                    frame.height,
                    frame.stride,
                )
            } catch (t: Throwable) {
                notifyError(ERROR_CORE, "nativeScanAnchors failed: ${t.message}", true)
                visionError("nativeScanAnchors failed: ${t.message}")
            }
        }
    }

    override fun runLiveOcrJson(resourceDir: String, x: Int, y: Int, w: Int, h: Int): String {
        synchronized(visionLock) {
            val handle = ensureVisionHandle(resourceDir)
                ?: return visionError("native vision handle creation failed")
            val frame = captureFrameCopy()
                ?: return visionError("no frame: create the virtual display first")
            return try {
                NativeCoreBridge.nativeRunOcr(
                    handle,
                    frame.buffer,
                    frame.width,
                    frame.height,
                    frame.stride,
                    x,
                    y,
                    w,
                    h,
                )
            } catch (t: Throwable) {
                notifyError(ERROR_CORE, "nativeRunOcr failed: ${t.message}", true)
                visionError("nativeRunOcr failed: ${t.message}")
            }
        }
    }

    override fun benchmarkNodeDetectorJson(resourceDir: String): String {
        synchronized(visionLock) {
            val handle = ensureVisionHandle(resourceDir)
                ?: return visionError("native vision handle creation failed")
            val frame = captureFrameCopy()
                ?: return visionError("no frame: create the virtual display first")
            return try {
                NativeCoreBridge.nativeBenchmarkNodeDetector(
                    handle,
                    frame.buffer,
                    frame.width,
                    frame.height,
                    frame.stride,
                )
            } catch (t: Throwable) {
                notifyError(ERROR_CORE, "nativeBenchmarkNodeDetector failed: ${t.message}", true)
                visionError("nativeBenchmarkNodeDetector failed: ${t.message}")
            }
        }
    }

    /** Copies the newest displayed frame into a direct buffer (vision calls). */
    private fun captureFrameCopy(): FrameCopy? {
        val capturer = frameCapturer ?: return null
        var copy: FrameCopy? = null
        val acquired = try {
            capturer.acquireLatestRgba { buffer, width, height, stride, _ ->
                // 1280x720 RGBA is 3.5 MB: copying it (~1 ms) keeps the capture
                // lock free while a 100-300 ms OCR/node inference runs.
                val needed = stride * (height - 1) + width * 4
                val direct = ByteBuffer.allocateDirect(needed)
                val source = buffer.duplicate()
                source.clear()
                source.limit(needed)
                direct.put(source)
                direct.position(0)
                copy = FrameCopy(direct, width, height, stride)
            }
        } catch (t: Throwable) {
            notifyError(ERROR_CAPTURE, "frame copy failed: ${t.message}", true)
            return null
        }
        return if (acquired) copy else null
    }

    /** Creates or reuses the native handle behind the one-shot vision calls. */
    private fun ensureVisionHandle(resourceDir: String): Long? {
        val dir = resourceDir.trim().ifBlank { DEFAULT_RESOURCE_DIR }
        if (visionHandle != 0L && visionResourceDir == dir) return visionHandle
        if (visionHandle != 0L) {
            destroyNativeHandle(visionHandle)
            visionHandle = 0L
            visionResourceDir = ""
        }
        // Zero-PC bootstrap: the resource bundle that ships inside the APK is
        // unpacked into `dir` before the native core loads the anchors/models.
        ensureBundledAssets(dir)
        val handle = try {
            NativeCoreBridge.nativeCreate(dir, bridgeCallback)
        } catch (t: Throwable) {
            notifyError(ERROR_CORE, "vision nativeCreate failed: ${t.message}", false)
            return null
        }
        if (handle == 0L) {
            notifyError(ERROR_CORE, "vision nativeCreate returned null handle", false)
            return null
        }
        visionHandle = handle
        visionResourceDir = dir
        notifyLog(Log.INFO, TAG, "vision native handle ready (resources=$dir)")
        return handle
    }

    /**
     * Makes sure the resource bundle shipped inside the APK is on disk before a
     * native handle is created. Idempotent (0 ms once verified) and a no-op for
     * dev APKs without `assets/aalc_bundle.zip`, so an `adb push`ed
     * `/data/local/tmp/aalc` keeps working.
     */
    private fun ensureBundledAssets(resourceDir: String) {
        try {
            if (BundledAssetExtractor.ensureExtracted(context, resourceDir)) {
                return
            }
            notifyLog(
                Log.DEBUG,
                TAG,
                "no bundled resource pack for $resourceDir (using the files on disk)",
            )
        } catch (t: Throwable) {
            notifyLog(Log.WARN, TAG, "bundled asset extraction failed: ${t.message}")
        }
    }

    private fun visionError(message: String): String {
        // String literals only: quotes/newlines would break the JSON reply.
        val sanitized = message.replace('"', '\'').replace('\n', ' ')
        return """{"ok":false,"error":"$sanitized"}"""
    }

    private data class FrameCopy(
        val buffer: ByteBuffer,
        val width: Int,
        val height: Int,
        val stride: Int,
    )

    // ------------------------------------------------------------------
    // Native core loop
    // ------------------------------------------------------------------

    @Synchronized
    override fun startCoreLoop(resourceDir: String, mode: String): Boolean {
        stopCoreLoop()

        // The legacy mode entry point carries no config: always the default cadence.
        captureIntervalMs = FRAME_INTERVAL_MS

        val requestedMode = normalizeMode(mode)
        val dir = resourceDir.trim().ifBlank { DEFAULT_RESOURCE_DIR }
        ensureBundledAssets(dir)
        val handle = try {
            synchronized(nativeLock) {
                NativeCoreBridge.nativeCreate(dir, bridgeCallback)
            }
        } catch (t: Throwable) {
            notifyError(ERROR_CORE, "nativeCreate failed: ${t.message}", false)
            return false
        }

        if (handle == 0L) {
            notifyError(ERROR_CORE, "nativeCreate returned null handle", false)
            return false
        }
        nativeHandle = handle

        val started = try {
            synchronized(nativeLock) {
                NativeCoreBridge.nativeStartLoop(handle, requestedMode)
            }
        } catch (t: Throwable) {
            notifyError(ERROR_CORE, "nativeStartLoop failed: ${t.message}", false)
            false
        }

        if (!started) {
            synchronized(nativeLock) { destroyNativeHandle(handle) }
            nativeHandle = 0L
            notifyError(ERROR_CORE, "nativeStartLoop refused mode=$requestedMode", false)
            return false
        }

        acquireRunWakeLock()
        startCaptureLoop()
        notifyState(STATE_CORE_RUNNING, "mode=$requestedMode")
        notifyLog(
            Log.INFO,
            TAG,
            "native core loop started handle=$handle mode=$requestedMode" +
                when (requestedMode) {
                    MODE_OBSERVE -> " (observe: frames/logs only, no taps)"
                    MODE_DAILY_DRY -> " (AALC daily engine, dry run: taps are planned)"
                    MODE_DAILY_LIVE -> " (AALC daily engine, live: taps are injected)"
                    else -> " (auto: real taps/swipes)"
                },
        )
        return true
    }

    /**
     * Maps every accepted spelling onto the two modes the engine knows.
     * `SMOKE`/`smoke`/`push` are historical aliases of `auto`.
     */
    private fun normalizeMode(mode: String): String {
        return when (mode.trim().lowercase(Locale.US)) {
            "" -> DEFAULT_MODE
            MODE_OBSERVE -> MODE_OBSERVE
            "smoke", "auto", "push" -> MODE_AUTO
            // AALC daily engine (native anchor step machine, no smoke FSM).
            "daily_enkephalin_dry", "daily_dry" -> MODE_DAILY_DRY
            "daily_enkephalin_live", "daily_live", "daily" -> MODE_DAILY_LIVE
            // Task pipelines: any known id (or `batch:...`) reaches the native
            // task runner unchanged; unknown ids are reported by the core.
            "daily_enkephalin", "daily_exp", "daily_thread", "daily_rewards",
            "mirror_dungeon" -> mode.trim().lowercase(Locale.US)
            else -> {
                if (mode.trim().lowercase(Locale.US).startsWith("batch:")) {
                    return mode.trim()
                }
                Log.w(TAG, "unknown core mode '$mode'; falling back to $DEFAULT_MODE")
                DEFAULT_MODE
            }
        }
    }

    // ------------------------------------------------------------------
    // Executable task pipelines (startTaskWithConfig)
    // ------------------------------------------------------------------

    /**
     * Starts one independent task pipeline (or a `batch:id1,id2,...` queue).
     *
     * The capture loop then hands every frame to the native task runner, which
     * answers with exactly one decision per frame and injects taps / swipes /
     * key events through [bridgeCallback].
     */
    @Synchronized
    override fun startTaskWithConfig(
        resourceDir: String,
        taskId: String,
        configJson: String,
    ): Boolean {
        stopCoreLoop()

        val task = taskId.trim()
        if (task.isEmpty()) {
            notifyError(ERROR_CORE, "startTaskWithConfig: empty task id", false)
            return false
        }
        val dir = resourceDir.trim().ifBlank { DEFAULT_RESOURCE_DIR }
        val config = configJson.trim().ifBlank { "{}" }
        captureIntervalMs = parseCaptureIntervalMs(config)

        ensureBundledAssets(dir)
        val handle = try {
            synchronized(nativeLock) {
                NativeCoreBridge.nativeCreate(dir, bridgeCallback)
            }
        } catch (t: Throwable) {
            notifyError(ERROR_CORE, "nativeCreate failed: ${t.message}", false)
            return false
        }

        if (handle == 0L) {
            notifyError(ERROR_CORE, "nativeCreate returned null handle", false)
            return false
        }
        nativeHandle = handle

        val started = try {
            synchronized(nativeLock) {
                NativeCoreBridge.nativeStartTask(handle, task, config)
            }
        } catch (t: Throwable) {
            notifyError(ERROR_CORE, "nativeStartTask failed: ${t.message}", false)
            false
        }

        if (!started) {
            synchronized(nativeLock) { destroyNativeHandle(handle) }
            nativeHandle = 0L
            notifyError(ERROR_CORE, "nativeStartTask refused task=$task", false)
            return false
        }

        if (parseKeepScreenOn(config)) {
            acquireRunWakeLock()
        }
        startCaptureLoop()
        notifyState(STATE_CORE_RUNNING, "task=$task")
        notifyLog(Log.INFO, TAG, "task pipeline started handle=$handle task=$task")
        return true
    }

    /**
     * Reads `screenshot_interval` (milliseconds) from the app's config JSON.
     *
     * Missing, malformed or out-of-range values fall back to
     * [FRAME_INTERVAL_MS]; a present value is clamped to the sane capture
     * window ([MIN_CAPTURE_INTERVAL_MS] .. [MAX_CAPTURE_INTERVAL_MS]). Invalid
     * JSON is non-fatal: the loop simply keeps the default cadence.
     */
    private fun parseCaptureIntervalMs(configJson: String): Long {
        return try {
            val root = JSONObject(configJson)
            // Absent -> the default; present -> clamped to the sane window.
            root.optLong("screenshot_interval", FRAME_INTERVAL_MS)
                .coerceIn(MIN_CAPTURE_INTERVAL_MS, MAX_CAPTURE_INTERVAL_MS)
        } catch (t: Throwable) {
            notifyLog(
                Log.WARN,
                TAG,
                "config screenshot_interval unreadable (${t.message}); using ${FRAME_INTERVAL_MS}ms",
            )
            FRAME_INTERVAL_MS
        }
    }

    private fun parseKeepScreenOn(configJson: String): Boolean {
        return try {
            JSONObject(configJson).optBoolean("keep_screen_on", true)
        } catch (_: Throwable) {
            true
        }
    }

    @Suppress("DEPRECATION")
    private fun acquireRunWakeLock() {
        releaseRunWakeLock()
        val pm = try {
            context?.getSystemService(Context.POWER_SERVICE) as? PowerManager
        } catch (_: Throwable) {
            null
        } ?: return
        val lock = try {
            pm.newWakeLock(
                PowerManager.SCREEN_DIM_WAKE_LOCK or PowerManager.ON_AFTER_RELEASE,
                "aalc:run_keep_screen_on",
            )
        } catch (_: Throwable) {
            try {
                pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "aalc:run_partial")
            } catch (_: Throwable) {
                null
            }
        } ?: return
        try {
            lock.setReferenceCounted(false)
            lock.acquire(6L * 60L * 60L * 1000L)
            runWakeLock = lock
            notifyLog(Log.INFO, TAG, "keep-screen-on WakeLock acquired for active task")
        } catch (t: Throwable) {
            Log.w(TAG, "could not acquire run WakeLock: ${t.message}")
        }
    }

    private fun releaseRunWakeLock() {
        val lock = runWakeLock
        runWakeLock = null
        if (lock != null) {
            try {
                if (lock.isHeld) lock.release()
            } catch (t: Throwable) {
                Log.w(TAG, "could not release run WakeLock: ${t.message}")
            }
        }
    }

    @Synchronized
    override fun stopCoreLoop() {
        captureJob?.cancel()
        captureJob = null
        releaseRunWakeLock()

        val handle = nativeHandle
        nativeHandle = 0L
        if (handle != 0L) {
            synchronized(nativeLock) {
                try {
                    NativeCoreBridge.nativeStopLoop(handle)
                } catch (t: Throwable) {
                    Log.w(TAG, "nativeStopLoop failed", t)
                }
                destroyNativeHandle(handle)
            }
            notifyState(STATE_CORE_STOPPED, "")
        }
    }

    private fun startCaptureLoop() {
        captureJob?.cancel()
        captureJob = scope.launch {
            while (isActive) {
                val capturer = frameCapturer ?: break
                val handle = nativeHandle
                if (handle != 0L) {
                    try {
                        capturer.acquireLatestRgba { buffer, width, height, stride, timestampMs ->
                            synchronized(nativeLock) {
                                if (nativeHandle == handle) {
                                    NativeCoreBridge.nativePushFrame(
                                        handle,
                                        buffer,
                                        width,
                                        height,
                                        stride,
                                        timestampMs,
                                    )
                                }
                            }
                        }
                    } catch (t: Throwable) {
                        notifyError(ERROR_CAPTURE, "frame capture failed: ${t.message}", true)
                        break
                    }
                }
                delay(captureIntervalMs)
            }
        }
    }

    private fun destroyNativeHandle(handle: Long) {
        try {
            NativeCoreBridge.nativeDestroy(handle)
        } catch (t: Throwable) {
            Log.w(TAG, "nativeDestroy failed", t)
        }
    }

    // ------------------------------------------------------------------
    // Event plumbing
    // ------------------------------------------------------------------

    override fun registerCallback(callback: IAalcEventCallback) {
        callbacks.register(callback)
    }

    override fun unregisterCallback(callback: IAalcEventCallback) {
        callbacks.unregister(callback)
    }

    private fun notifyState(stateName: String, detail: String) {
        if (stateName == "ALL_TASKS_DONE" || stateName == "TASK_FAILED" ||
            stateName == "FAILED" || stateName == STATE_CORE_STOPPED
        ) {
            releaseRunWakeLock()
        }
        Log.d(TAG, "state=$stateName ${detail.takeIf { it.isNotBlank() }.orEmpty()}")
        broadcast { it.onStateChanged(stateName, detail) }
    }

    private fun notifyLog(
        level: Int,
        tag: String,
        message: String,
        timestampMs: Long = System.currentTimeMillis(),
    ) {
        Log.println(level, tag, message)
        broadcast { it.onLogEvent(level, tag, message, timestampMs) }
    }

    private fun notifyError(code: Int, message: String, recoverable: Boolean) {
        Log.e(TAG, "error #$code $message recoverable=$recoverable")
        broadcast { it.onError(code, message, recoverable) }
    }

    private fun broadcast(action: (IAalcEventCallback) -> Unit) {
        if (!callbacksAlive) return
        synchronized(broadcastLock) {
            val count = try {
                callbacks.beginBroadcast()
            } catch (t: Throwable) {
                Log.w(TAG, "beginBroadcast failed", t)
                return
            }

            try {
                for (index in 0 until count) {
                    try {
                        action(callbacks.getBroadcastItem(index))
                    } catch (t: RemoteException) {
                        Log.w(TAG, "callback died", t)
                    } catch (t: Throwable) {
                        Log.w(TAG, "callback dispatch failed", t)
                    }
                }
            } finally {
                callbacks.finishBroadcast()
            }
        }
    }

    override fun installAssetBundleFromFd(
        zipFd: ParcelFileDescriptor?,
        resourceDir: String?,
        sha256: String?,
        isLite: Boolean,
    ): Boolean {
        if (zipFd == null) return false
        val targetDir = resourceDir?.trim().orEmpty().ifEmpty { DEFAULT_RESOURCE_DIR }
        val ok = try {
            zipFd.use { pfd ->
                BundledAssetExtractor.installFromFd(
                    context = context,
                    zipFd = pfd,
                    targetDirPath = targetDir,
                    sha256 = sha256.orEmpty(),
                    isLite = isLite,
                )
            }
        } catch (t: Throwable) {
            notifyError(ERROR_CORE, "hot-update install failed: ${t.message}", true)
            false
        }
        if (ok) {
            synchronized(visionLock) {
                if (visionHandle != 0L) {
                    destroyNativeHandle(visionHandle)
                    visionHandle = 0L
                    visionResourceDir = ""
                }
            }
            notifyLog(
                Log.INFO,
                TAG,
                "hot-update applied (${if (isLite) "lite" else "full"}) to $targetDir; vision handle reset",
            )
        }
        return ok
    }

    // ------------------------------------------------------------------
    // Teardown
    // ------------------------------------------------------------------

    @Synchronized
    override fun destroy() {
        stopCoreLoop()
        releaseRunWakeLock()
        releaseDisplay()

        synchronized(visionLock) {
            if (visionHandle != 0L) {
                destroyNativeHandle(visionHandle)
                visionHandle = 0L
                visionResourceDir = ""
            }
        }

        callbacksAlive = false
        callbacks.kill()
        scope.cancel()
        inputInjector.shutdown()
        Log.i(TAG, "daemon service destroyed")
    }

    @Synchronized
    private fun releaseDisplay() {
        captureJob?.cancel()
        captureJob = null

        val handle = displayHandle
        displayHandle = null
        handle?.release()

        val capturer = frameCapturer
        frameCapturer = null
        capturer?.close()
    }

    private fun currentDisplayId(): Int {
        val id = displayHandle?.displayId ?: return -1
        return if (id >= 0) id else -1
    }

    companion object {
        private const val TAG = "AalcDaemon"

        // Observe first is the safe default for a live debug session: the core
        // matches and logs decisions but never taps. "auto" performs real taps.
        private const val MODE_OBSERVE = "observe"
        private const val MODE_AUTO = "auto"
        private const val MODE_DAILY_DRY = "daily_enkephalin_dry"
        private const val MODE_DAILY_LIVE = "daily_enkephalin_live"
        private const val DEFAULT_MODE = MODE_OBSERVE

        /** Shared runtime asset root pushed to /data/local/tmp/aalc. */
        const val DEFAULT_RESOURCE_DIR = DaemonConstants.RESOURCE_DIR
        private const val FRAME_INTERVAL_MS = 120L

        /** Accepted `screenshot_interval` window: faster than 100 ms is pointless
         * for a 60 Hz game on a virtual display, slower than 2 s starves the
         * native task runner. */
        private const val MIN_CAPTURE_INTERVAL_MS = 100L
        private const val MAX_CAPTURE_INTERVAL_MS = 2000L

        private const val STATE_DISPLAY_READY = "DISPLAY_READY"
        private const val STATE_CORE_RUNNING = "CORE_RUNNING"
        private const val STATE_CORE_STOPPED = "CORE_STOPPED"

        private const val ERROR_DISPLAY = 1001
        private const val ERROR_LAUNCH = 1002
        private const val ERROR_CAPTURE = 1003
        private const val ERROR_INPUT = 1004
        private const val ERROR_CORE = 1005

        private val PACKAGE_NAME_PATTERN = Regex("^[A-Za-z0-9._]+$")
        private val COMPONENT_PATTERN = Regex("^[A-Za-z0-9._/$]+$")
    }
}
