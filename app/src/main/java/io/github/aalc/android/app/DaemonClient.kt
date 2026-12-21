package io.github.aalc.android.app

import android.content.ComponentName
import android.content.Context
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.os.IBinder
import android.os.SystemClock
import android.util.Log
import io.github.aalc.android.app.data.AppLogStore
import io.github.aalc.android.daemon.AalcShizukuUserService
import io.github.aalc.android.ipc.DaemonConstants
import io.github.aalc.android.ipc.IAalcDaemonService
import io.github.aalc.android.ipc.IAalcEventCallback
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import rikka.shizuku.Shizuku
import java.time.LocalTime
import java.time.format.DateTimeFormatter
import java.util.Locale

/** Which privileged host the daemon is currently running in (Shizuku only). */
enum class Privilege { NONE, SHIZUKU }

/** One line of the in-app live log console. */
data class LogEntry(
    val time: String,
    val level: String,
    val tag: String,
    val message: String,
    /** Wall-clock time used by persistent log files / feedback window filtering. */
    val epochMs: Long = System.currentTimeMillis(),
)

/**
 * Everything the AALC UI needs, published as one immutable snapshot.
 * Bitmaps and log lists are replaced on update so Compose sees real changes.
 */
data class DebugUiState(
    val privilege: Privilege = Privilege.NONE,
    val shizukuAvailable: Boolean = false,
    val connecting: Boolean = false,
    val connected: Boolean = false,
    val displayId: Int = -1,
    val displayWidth: Int = DaemonConstants.VIRTUAL_WIDTH,
    val displayHeight: Int = DaemonConstants.VIRTUAL_HEIGHT,
    val preview: Bitmap? = null,
    val livePreviewEnabled: Boolean = true,
    val inForeground: Boolean = true,
    val previewFps: Float = 0f,
    val coreLoopRunning: Boolean = false,
    val activeTaskId: String? = null,
    val fsmState: String = "IDLE",
    /** Pretty-ish JSON of the last M2/M3 vision result (anchors / OCR / node). */
    val visionResult: String = "",
    val visionTag: String = "",
    val logs: List<LogEntry> = emptyList(),
)

/**
 * Thin AIDL client for the AALC Shizuku daemon.
 *
 * The daemon runs as a Shizuku user service ([AalcShizukuUserService]); the
 * Shizuku server grants it the shell UID (2000), which is enough for the
 * virtual display and touch injection used here. There is no root path.
 *
 * All binder traffic is pushed onto [Dispatchers.IO]; UI only observes [state].
 */
class DaemonClient(private val context: Context) {

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val timeFormat = DateTimeFormatter.ofPattern("HH:mm:ss", Locale.US)
    private val logStore = AppLogStore.get(context)

    private val _state = MutableStateFlow(DebugUiState(shizukuAvailable = pingShizuku()))
    val state: StateFlow<DebugUiState> = _state.asStateFlow()

    @Volatile
    private var service: IAalcDaemonService? = null

    /**
     * The user-service binding args. `null` means "not bound".
     *
     * This is the single source of truth for "may I bind again?": it MUST be
     * cleared on every teardown path (detach, timeout, null binder), otherwise
     * `bindShizukuUserService()` early-returns forever and the UI can never
     * reconnect after the Shizuku server restarts.
     */
    @Volatile
    private var shizukuArgs: Shizuku.UserServiceArgs? = null
    private var livePreviewJob: Job? = null
    /// 6 s watchdog for one `bindUserService` round-trip.
    private var bindTimeoutJob: Job? = null
    /// `elapsedRealtime()` of the current `connecting = true` transition.
    @Volatile
    private var connectingSinceMs = 0L
    /// One automatic clean-retry per user-initiated connect attempt.
    @Volatile
    private var bindAutoRetried = false

    // ------------------------------------------------------------------
    // Shizuku connection
    // ------------------------------------------------------------------

    private val shizukuConnection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, binder: IBinder?) =
            attach(Privilege.SHIZUKU, binder)

        override fun onServiceDisconnected(name: ComponentName?) =
            detach("Shizuku user service disconnected")
    }

    /** Shizuku 13 delivers permission results through this listener (main thread). */
    private val permissionListener = Shizuku.OnRequestPermissionResultListener { code, result ->
        if (code == REQUEST_CODE) {
            onShizukuPermissionResult(result == PackageManager.PERMISSION_GRANTED)
        }
    }

    /**
     * Fires when the Shizuku *server* comes up (e.g. started after the app, or
     * restarted by the user). Sticky, so an already-running server reports in
     * immediately at registration time.
     */
    private val binderReceivedListener = Shizuku.OnBinderReceivedListener {
        _state.update { it.copy(shizukuAvailable = true) }
        log("I", "shizuku", "Shizuku server binder 已就绪（可以连接了）")
    }

    /**
     * Fires when the Shizuku server dies (killed / crashed / updated). Without
     * this the client kept a dead binder and every AIDL call failed silently.
     */
    private val binderDeadListener = Shizuku.OnBinderDeadListener {
        _state.update { it.copy(shizukuAvailable = false) }
        log("E", "shizuku", "Shizuku server binder 已断开")
        detach("Shizuku server binder died")
    }

    init {
        runCatching { Shizuku.addRequestPermissionResultListener(permissionListener) }
        runCatching { Shizuku.addBinderReceivedListenerSticky(binderReceivedListener) }
            .onFailure { log("W", "shizuku", "addBinderReceivedListenerSticky: ${it.message}") }
        runCatching { Shizuku.addBinderDeadListener(binderDeadListener) }
            .onFailure { log("W", "shizuku", "addBinderDeadListener: ${it.message}") }
        log("I", "app", "AALC 客户端就绪")
        if (_state.value.shizukuAvailable) {
            val granted = runCatching { Shizuku.checkSelfPermission() == PackageManager.PERMISSION_GRANTED }
                .getOrDefault(false)
            log("I", "shizuku", "Shizuku binder 已检测到 (permission granted=$granted)")
        } else {
            log("W", "shizuku", "Shizuku binder 不可达 — 请先启动 Shizuku")
        }
    }

    /** True when the Shizuku server binder is alive. Never throws. */
    fun pingShizuku(): Boolean = runCatching { Shizuku.pingBinder() }.getOrDefault(false)

    /**
     * Requests the Shizuku permission if needed, then binds the user service.
     *
     * Every Shizuku entry point is wrapped: on a dead binder Shizuku throws
     * `IllegalStateException` instead of returning false, which used to take
     * the whole UI down. A tap while a previous attempt is still "connecting"
     * force-cancels the stale attempt instead of being silently swallowed.
     */
    fun connectShizuku() {
        val current = _state.value
        if (current.connected) {
            log("I", "shizuku", "已经连接，无需重复连接")
            return
        }
        if (current.connecting) {
            val stuckMs = SystemClock.elapsedRealtime() - connectingSinceMs
            if (stuckMs < STUCK_CONNECTING_MS) {
                log("I", "shizuku", "正在连接中（已 ${stuckMs}ms），请稍候…")
                return
            }
            log("W", "shizuku", "连接已卡住 ${stuckMs}ms，强制清理残留绑定并重试")
            unbindAndDetach("stale Shizuku connection cancelled by user tap")
        }

        bindAutoRetried = false

        if (!pingShizuku()) {
            log("E", "shizuku", "Shizuku binder 不可用；请先启动 Shizuku")
            _state.update { it.copy(shizukuAvailable = false) }
            return
        }
        _state.update { it.copy(shizukuAvailable = true) }

        // `isPreV11` / `checkSelfPermission` both throw IllegalStateException
        // when the binder is gone: never let that escape to the caller.
        val granted = runCatching {
            Shizuku.isPreV11() || Shizuku.checkSelfPermission() == PackageManager.PERMISSION_GRANTED
        }.onFailure {
            log("W", "shizuku", "checkSelfPermission failed: ${it.message}")
        }.getOrDefault(false)

        if (granted) {
            bindShizukuUserService()
        } else {
            _state.update { it.copy(connecting = true) }
            connectingSinceMs = SystemClock.elapsedRealtime()
            log("I", "shizuku", "正在请求 Shizuku 权限…")
            runCatching { Shizuku.requestPermission(REQUEST_CODE) }
                .onFailure {
                    _state.update { state -> state.copy(connecting = false) }
                    connectingSinceMs = 0L
                    log("E", "shizuku", "requestPermission failed: ${it.message}")
                }
        }
    }

    /** Called by the Shizuku permission listener (or an Activity fallback). */
    fun onShizukuPermissionResult(granted: Boolean) {
        if (granted) {
            log("I", "shizuku", "Shizuku 权限已授予")
            bindShizukuUserService()
        } else {
            _state.update { it.copy(connecting = false) }
            log("E", "shizuku", "Shizuku 权限被拒绝")
        }
    }

    private fun bindShizukuUserService() {
        if (_state.value.connected || shizukuArgs != null) return

        val args = Shizuku.UserServiceArgs(
            ComponentName(context.packageName, AalcShizukuUserService::class.java.name),
        )
            .tag(USER_SERVICE_TAG)
            .daemon(false)
            .processNameSuffix("daemon")
            .debuggable(BuildConfig.DEBUG)
            .version(BuildConfig.VERSION_CODE)

        shizukuArgs = args
        _state.update { it.copy(connecting = true) }
        connectingSinceMs = SystemClock.elapsedRealtime()
        log("I", "shizuku", "正在绑定 Shizuku 用户服务…")

        // Watchdog: a stale user-service process (e.g. left over from a killed
        // Shizuku server) makes bindUserService() call back never. Without this
        // the UI stayed on "connecting" forever with no way out.
        bindTimeoutJob?.cancel()
        bindTimeoutJob = scope.launch {
            delay(BIND_TIMEOUT_MS)
            val latest = _state.value
            if (latest.connected || !latest.connecting) return@launch
            if (shizukuArgs !== args) return@launch  // superseded by a newer bind
            log("E", "shizuku", "绑定超时（${BIND_TIMEOUT_MS}ms）：清理残留用户服务后重试")
            unbindAndDetach("Shizuku user service bind timed out")
            if (!bindAutoRetried) {
                bindAutoRetried = true
                log("W", "shizuku", "自动以干净状态重试一次绑定…")
                delay(600)
                if (!_state.value.connected) bindShizukuUserService()
            } else {
                _state.update { it.copy(shizukuAvailable = false) }
                log("E", "shizuku", "自动重试仍失败：请确认 Shizuku 正在运行且已授权本应用，然后再次点击连接")
            }
        }

        runCatching { Shizuku.bindUserService(args, shizukuConnection) }
            .onFailure {
                bindTimeoutJob?.cancel()
                bindTimeoutJob = null
                shizukuArgs = null
                connectingSinceMs = 0L
                _state.update { state -> state.copy(connecting = false) }
                log("E", "shizuku", "bindUserService failed: ${it.message}")
            }
    }

    /**
     * Unbinds (best effort) and then tears the client state down. Used by every
     * recovery path so `shizukuArgs` can never stay set on a dead binding.
     */
    private fun unbindAndDetach(reason: String) {
        val args = shizukuArgs
        if (args != null) {
            runCatching { Shizuku.unbindUserService(args, shizukuConnection, true) }
                .onFailure { log("W", "shizuku", "unbindUserService: ${it.message}") }
        }
        detach(reason)
    }

    private fun attach(privilege: Privilege, binder: IBinder?) {
        if (binder == null) {
            // A null binder means the bind failed: drop the args so the next
            // connectShizuku() tap can bind again.
            bindTimeoutJob?.cancel()
            bindTimeoutJob = null
            shizukuArgs = null
            connectingSinceMs = 0L
            _state.update { it.copy(connecting = false) }
            log("E", "client", "$privilege service returned a null binder")
            return
        }

        bindTimeoutJob?.cancel()
        bindTimeoutJob = null
        bindAutoRetried = false
        connectingSinceMs = 0L

        val remote = IAalcDaemonService.Stub.asInterface(binder)
        service = remote
        _state.update {
            it.copy(
                privilege = privilege,
                shizukuAvailable = true,
                connecting = false,
                connected = true,
                displayId = -1,
            )
        }
        log("I", "client", "${privilege.name.lowercase(Locale.US)} daemon connected")

        runCatching { remote.registerCallback(callback) }
            .onFailure { log("E", "client", "registerCallback failed: ${it.message}") }

        scope.launch {
            refreshDisplayId()
            syncLivePreviewLoop()
        }
    }

    private fun detach(reason: String) {
        bindTimeoutJob?.cancel()
        bindTimeoutJob = null
        // CRITICAL: without this the next bindShizukuUserService() early-returns
        // forever (`if (connected || shizukuArgs != null) return`).
        shizukuArgs = null
        connectingSinceMs = 0L
        livePreviewJob?.cancel()
        livePreviewJob = null
        service = null
        _state.update {
            it.copy(
                connected = false,
                connecting = false,
                privilege = Privilege.NONE,
                displayId = -1,
                previewFps = 0f,
                coreLoopRunning = false,
                activeTaskId = null,
                fsmState = "IDLE",
            )
        }
        log("W", "client", reason)
    }

    /** Stops the core loop, tears the daemon down and releases the privilege channel. */
    fun disconnect() {
        bindTimeoutJob?.cancel()
        bindTimeoutJob = null
        connectingSinceMs = 0L
        livePreviewJob?.cancel()
        livePreviewJob = null
        val remote = service
        service = null

        if (remote != null) {
            runCatching { remote.stopCoreLoop() }
            runCatching { remote.unregisterCallback(callback) }
            runCatching { remote.destroy() }
        }

        shizukuArgs?.let { args ->
            runCatching { Shizuku.unbindUserService(args, shizukuConnection, true) }
                .onFailure { log("W", "shizuku", "unbindUserService: ${it.message}") }
        }
        shizukuArgs = null

        _state.update {
            it.copy(
                privilege = Privilege.NONE,
                connected = false,
                connecting = false,
                displayId = -1,
                previewFps = 0f,
                coreLoopRunning = false,
                activeTaskId = null,
                fsmState = "IDLE",
            )
        }
        log("I", "client", "已断开连接")
    }

    // ------------------------------------------------------------------
    // Live Virtual Display Preview (~4 FPS, lifecycle-aware)
    // ------------------------------------------------------------------

    fun setLivePreviewEnabled(enabled: Boolean) {
        _state.update { it.copy(livePreviewEnabled = enabled) }
        syncLivePreviewLoop()
    }

    fun onForegroundChanged(foreground: Boolean) {
        _state.update { it.copy(inForeground = foreground) }
        syncLivePreviewLoop()
    }

    private fun syncLivePreviewLoop() {
        val current = _state.value
        val shouldPoll = current.connected &&
            current.displayId >= 0 &&
            current.livePreviewEnabled &&
            current.inForeground

        if (!shouldPoll) {
            livePreviewJob?.cancel()
            livePreviewJob = null
            if (current.previewFps != 0f) {
                _state.update { it.copy(previewFps = 0f) }
            }
            return
        }

        if (livePreviewJob?.isActive == true) return

        livePreviewJob = scope.launch {
            var lastFrameTimeMs = 0L
            var smoothedFps = 0f
            while (isActive) {
                val remote = service ?: break
                val startMs = SystemClock.elapsedRealtime()
                val decoded = withContext(Dispatchers.IO) {
                    runCatching {
                        val bytes = remote.captureSingleFramePng()
                        if (bytes != null && bytes.isNotEmpty()) {
                            BitmapFactory.decodeByteArray(bytes, 0, bytes.size)
                        } else {
                            null
                        }
                    }.getOrNull()
                }

                if (decoded != null) {
                    val nowMs = SystemClock.elapsedRealtime()
                    if (lastFrameTimeMs > 0L) {
                        val dt = (nowMs - lastFrameTimeMs).coerceAtLeast(1L)
                        val instantFps = 1000f / dt.toFloat()
                        smoothedFps = if (smoothedFps == 0f) instantFps else smoothedFps * 0.65f + instantFps * 0.35f
                    }
                    lastFrameTimeMs = nowMs
                    _state.update { it.copy(preview = decoded, previewFps = smoothedFps) }
                } else {
                    _state.update { it.copy(previewFps = 0f) }
                }

                val elapsed = SystemClock.elapsedRealtime() - startMs
                val waitMs = (LIVE_PREVIEW_INTERVAL_MS - elapsed).coerceAtLeast(40L)
                delay(waitMs)
            }
        }
    }

    // ------------------------------------------------------------------
    // Display, game launch, capture, input & core control
    // ------------------------------------------------------------------

    fun initVirtualDisplay(
        width: Int = _state.value.displayWidth,
        height: Int = _state.value.displayHeight,
        dpi: Int = DaemonConstants.VIRTUAL_DPI,
    ) = command("display") { remote ->
        val ok = remote.initVirtualDisplay(width, height, dpi)
        log(if (ok) "I" else "E", "display", "initVirtualDisplay($width×$height@$dpi) -> $ok")
        if (ok) {
            _state.update { it.copy(displayWidth = width, displayHeight = height) }
            refreshDisplayId()
        }
    }

    fun launchGame(packageName: String) = command("display") { remote ->
        val ok = remote.launchGameOnDisplay(packageName)
        log(if (ok) "I" else "E", "display", "launchGameOnDisplay($packageName) -> $ok")
        if (ok) refreshDisplayId()
    }

    fun initDisplayAndLaunchGame(
        packageName: String,
        width: Int = _state.value.displayWidth,
        height: Int = _state.value.displayHeight,
        dpi: Int = DaemonConstants.VIRTUAL_DPI,
    ) = command("display") { remote ->
        if (remote.virtualDisplayId < 0) {
            val okInit = remote.initVirtualDisplay(width, height, dpi)
            log(if (okInit) "I" else "E", "display", "initVirtualDisplay($width×$height@$dpi) -> $okInit")
            if (okInit) {
                _state.update { it.copy(displayWidth = width, displayHeight = height) }
            }
        }
        val okLaunch = remote.launchGameOnDisplay(packageName)
        log(if (okLaunch) "I" else "E", "display", "launchGameOnDisplay($packageName) -> $okLaunch")
        _state.update { it.copy(livePreviewEnabled = true) }
        refreshDisplayId()
    }

    fun capturePreview() = command("capture") { remote ->
        // The daemon returns a JPEG (<=640x360, ~30-60 KB) so the Binder reply
        // stays far below the 1 MB transaction limit. BitmapFactory decodes it.
        val jpeg = remote.captureSingleFramePng()
        if (jpeg == null || jpeg.isEmpty()) {
            log("W", "capture", "captureSingleFramePng returned no frame")
            return@command
        }

        val bitmap = withContext(Dispatchers.Default) {
            BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size)
        }
        if (bitmap == null) {
            log("E", "capture", "preview decode failed (${jpeg.size} bytes)")
            return@command
        }

        _state.update { old -> old.copy(preview = bitmap) }
        log("I", "capture", "单帧刷新 ${bitmap.width}×${bitmap.height} (${jpeg.size} B)")
    }

    fun injectTap(x: Int, y: Int, durationMs: Int = 60) = command("input") { remote ->
        val ok = remote.injectTestTap(x, y, durationMs)
        log(if (ok) "I" else "E", "input", "injectTestTap($x, $y, ${durationMs}ms) -> $ok")
    }

    fun injectSwipe(x1: Int, y1: Int, x2: Int, y2: Int, durationMs: Int = 300) =
        command("input") { remote ->
            val ok = remote.injectTestSwipe(x1, y1, x2, y2, durationMs)
            log(
                if (ok) "I" else "E",
                "input",
                "injectTestSwipe($x1,$y1 -> $x2,$y2, ${durationMs}ms) -> $ok",
            )
        }

    fun startTask(
        taskId: String,
        configJson: String,
        resourceDir: String = DaemonConstants.RESOURCE_DIR,
    ) = command("core") { remote ->
        val dir = resourceDir.trim().ifBlank { DaemonConstants.RESOURCE_DIR }
        val ok = remote.startTaskWithConfig(dir, taskId, configJson)
        if (ok) {
            _state.update { it.copy(coreLoopRunning = true, activeTaskId = taskId) }
        }
        log(if (ok) "I" else "E", "core", "startTaskWithConfig($taskId) -> $ok")
    }

    fun startCoreLoop(
        mode: String = CORE_MODE_OBSERVE,
        resourceDir: String = DaemonConstants.RESOURCE_DIR,
    ) = command("core") { remote ->
        val dir = resourceDir.trim().ifBlank { DaemonConstants.RESOURCE_DIR }
        val ok = remote.startCoreLoop(dir, mode)
        if (ok) _state.update { it.copy(coreLoopRunning = true, activeTaskId = mode) }
        log(if (ok) "I" else "E", "core", "startCoreLoop($dir, $mode) -> $ok")
    }

    /** AALC daily engine: dry run plans the taps, live injects them. */
    fun startDailyEnkephalin(dryRun: Boolean, resourceDir: String = DaemonConstants.RESOURCE_DIR) =
        startCoreLoop(if (dryRun) CORE_MODE_DAILY_DRY else CORE_MODE_DAILY_LIVE, resourceDir)

    fun stopCoreLoop() = command("core") { remote ->
        remote.stopCoreLoop()
        _state.update { it.copy(coreLoopRunning = false, activeTaskId = null, fsmState = "IDLE") }
        log("I", "core", "stopCoreLoop()")
    }

    /**
     * Instant user interrupt: stops the automated core loop immediately while
     * keeping the virtual display and live preview alive for manual intervention.
     */
    fun interruptTask() = command("core") { remote ->
        remote.stopCoreLoop()
        _state.update { it.copy(coreLoopRunning = false, activeTaskId = null, fsmState = "INTERRUPTED") }
        log("W", "core", "已立即中断自动任务（虚拟屏与实时预览保持运行，可直接手动点按）")
    }

    // ------------------------------------------------------------------
    // M2/M3 live vision: OpenCV anchors, RapidOCR (ONNX), MD node detector
    // ------------------------------------------------------------------

    /** Real OpenCV `TM_CCOEFF_NORMED` scan of the AALC lobby/enkephalin anchors. */
    fun scanAalcAnchors(resourceDir: String = DaemonConstants.RESOURCE_DIR) =
        command("anchors") { remote ->
            val json = remote.scanAalcAnchorsJson(resourceDir.trim())
            publishVision("anchors", json)
        }

    /**
     * Real RapidOCR PP-OCRv4 over the whole frame or a ROI.
     * `w <= 0 || h <= 0` means "full 1280x720 frame".
     */
    fun runLiveOcr(
        resourceDir: String = DaemonConstants.RESOURCE_DIR,
        x: Int = 0,
        y: Int = 0,
        w: Int = 0,
        h: Int = 0,
        label: String = "ocr",
    ) = command("ocr") { remote ->
        val json = remote.runLiveOcrJson(resourceDir.trim(), x, y, w, h)
        publishVision(label, json)
    }

    /** One `best.onnx` inference pass (AALC Mirror Dungeon map node detector). */
    fun benchmarkNodeDetector(resourceDir: String = DaemonConstants.RESOURCE_DIR) =
        command("node") { remote ->
            val json = remote.benchmarkNodeDetectorJson(resourceDir.trim())
            publishVision("node", json)
        }

    /** AALC run-control hotkey (P / Enter / Esc) into the virtual display. */
    fun injectKey(keyCode: Int, label: String) = command("input") { remote ->
        val ok = remote.injectKeyEvent(keyCode)
        log(if (ok) "I" else "E", "input", "injectKeyEvent($label=$keyCode) -> $ok")
    }

    private fun publishVision(tag: String, json: String) {
        val trimmed = if (json.length > MAX_VISION_CHARS) {
            json.take(MAX_VISION_CHARS) + "\n… (truncated)"
        } else {
            json
        }
        _state.update { it.copy(visionResult = trimmed, visionTag = tag) }
        val ok = json.contains("\"ok\":true")
        log(if (ok) "I" else "E", tag, summarizeVision(json))
    }

    /** Compact one-line summary for the log console (the JSON box shows the rest). */
    private fun summarizeVision(json: String): String {
        if (json.isBlank()) return "(empty reply from daemon)"
        val keys = listOf(
            "ok", "matched_count", "known_count", "box_count", "line_count",
            "detections", "det_ms", "rec_ms", "total_ms", "infer_ms", "error",
        )
        val parts = keys.mapNotNull { key ->
            Regex("\"$key\":\"?([^,\"}]+)").find(json)?.let { "$key=${it.groupValues[1]}" }
        }
        return if (parts.isEmpty()) json.take(240) else parts.joinToString(" ")
    }

    fun clearLogs() = _state.update { it.copy(logs = emptyList()) }

    /** Cancels pending work and releases the daemon. */
    fun close() {
        runCatching { Shizuku.removeRequestPermissionResultListener(permissionListener) }
        runCatching { Shizuku.removeBinderReceivedListener(binderReceivedListener) }
        runCatching { Shizuku.removeBinderDeadListener(binderDeadListener) }
        disconnect()
        scope.cancel()
    }

    // ------------------------------------------------------------------
    // Plumbing
    // ------------------------------------------------------------------

    /** Runs [block] on IO against the live binder, logging failures instead of crashing. */
    private fun command(tag: String, block: suspend (IAalcDaemonService) -> Unit) {
        val remote = service
        if (remote == null) {
            log("E", tag, "尚未连接 Shizuku Daemon")
            return
        }
        scope.launch {
            try {
                withContext(Dispatchers.IO) { block(remote) }
            } catch (t: Throwable) {
                log("E", tag, "AIDL call failed: ${t.message}")
            }
        }
    }

    private suspend fun refreshDisplayId() {
        val remote = service ?: return
        val id = withContext(Dispatchers.IO) {
            runCatching { remote.virtualDisplayId }.getOrDefault(-1)
        }
        _state.update { it.copy(displayId = id) }
        syncLivePreviewLoop()
    }

    /** Daemon events arrive on binder threads; StateFlow updates are thread-safe. */
    private val callback = object : IAalcEventCallback.Stub() {
        override fun onStateChanged(stateName: String?, detail: String?) {
            val state = stateName ?: "UNKNOWN"
            val isTerminal = state == "ALL_TASKS_DONE" || state == "CORE_STOPPED" || state == "IDLE"
            _state.update {
                if (isTerminal) {
                    it.copy(fsmState = state, coreLoopRunning = false, activeTaskId = null)
                } else {
                    it.copy(fsmState = state)
                }
            }
            log("I", "fsm", listOfNotNull(stateName, detail?.takeIf(String::isNotBlank))
                .joinToString(" ") { it })
        }

        override fun onLogEvent(level: Int, tag: String?, message: String?, timestampMs: Long) {
            log(levelName(level), tag ?: "daemon", message ?: "")
        }

        override fun onError(errorCode: Int, message: String?, recoverable: Boolean) {
            log("E", "daemon", "#$errorCode ${message.orEmpty()} (recoverable=$recoverable)")
        }
    }

    /**
     * Pushes a verified hot-update zip into the Shizuku daemon (`/data/local/tmp/aalc`)
     * via a read-only Binder `ParcelFileDescriptor` (zero chmod / world-readable temp files).
     */
    suspend fun installAssetBundle(
        zipFile: java.io.File,
        sha256: String,
        isLite: Boolean,
        resourceDir: String = DaemonConstants.RESOURCE_DIR,
    ): Boolean = withContext(Dispatchers.IO) {
        val svc = service ?: return@withContext false
        if (!zipFile.isFile) return@withContext false
        val ok = runCatching {
            android.os.ParcelFileDescriptor.open(
                zipFile,
                android.os.ParcelFileDescriptor.MODE_READ_ONLY,
            ).use { pfd ->
                svc.installAssetBundleFromFd(pfd, resourceDir, sha256, isLite)
            }
        }.onFailure { err ->
            log("E", "updater", "daemon hot-update IPC failed: ${err.message}")
        }.getOrDefault(false)
        if (ok) {
            log("I", "updater", "daemon applied ${if (isLite) "lite" else "full"} hot-update (${sha256.take(8)})")
        }
        ok
    }

    private fun log(level: String, tag: String, message: String) {
        Log.d(LOG_TAG, "[$level/$tag] $message")
        val nowMs = System.currentTimeMillis()
        val entry = LogEntry(
            time = LocalTime.now().format(timeFormat),
            level = level,
            tag = tag,
            message = message,
            epochMs = nowMs,
        )
        // Persist every console line so diagnostics survive restarts/reboots and
        // can be collected into the manual feedback zip.
        logStore.append(entry)
        _state.update { old -> old.copy(logs = (old.logs + entry).takeLast(MAX_LOG_LINES)) }
    }

    private fun levelName(level: Int): String = when {
        level >= Log.ASSERT -> "E"
        level >= Log.ERROR -> "E"
        level >= Log.WARN -> "W"
        level >= Log.INFO -> "I"
        level >= Log.DEBUG -> "D"
        else -> "V"
    }

    companion object {
        /** Request code used for the Shizuku permission round-trip. */
        const val REQUEST_CODE = 0x5A1C

        /** Tag shown by the Shizuku manager for the user-service process. */
        const val USER_SERVICE_TAG = "aalc-daemon"

        /** Observe mode: the core matches/logs but never taps (safe default). */
        const val CORE_MODE_OBSERVE = "observe"

        /** Auto mode: the core performs real taps/swipes on the display. */
        const val CORE_MODE_AUTO = "auto"

        /** AALC daily engine, dry run: plans the Enkephalin taps, never injects. */
        const val CORE_MODE_DAILY_DRY = "daily_enkephalin_dry"

        /** AALC daily engine, live: injects the Enkephalin taps for real. */
        const val CORE_MODE_DAILY_LIVE = "daily_enkephalin_live"

        /** ~4 FPS live preview polling interval. */
        private const val LIVE_PREVIEW_INTERVAL_MS = 250L

        /** How long one `bindUserService` round-trip may take before cleanup. */
        private const val BIND_TIMEOUT_MS = 6_000L

        /** A tap on "connect" older than this force-cancels a stale attempt. */
        private const val STUCK_CONNECTING_MS = BIND_TIMEOUT_MS

        private const val MAX_LOG_LINES = 200

        /** Cap for the vision JSON box so a huge OCR reply cannot bloat the UI. */
        private const val MAX_VISION_CHARS = 4000
        private const val LOG_TAG = "AalcDebug"

        @Volatile
        private var instance: DaemonClient? = null

        /**
         * Process-wide client so a configuration change (rotation) does not tear
         * down the daemon or the running core loop. Application context only.
         */
        fun get(context: Context): DaemonClient =
            instance ?: synchronized(this) {
                instance ?: DaemonClient(context.applicationContext).also { instance = it }
            }
    }
}
