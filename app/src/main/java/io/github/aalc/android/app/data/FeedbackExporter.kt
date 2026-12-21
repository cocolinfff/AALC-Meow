package io.github.aalc.android.app.data

import android.content.Context
import android.os.Build
import io.github.aalc.android.app.BuildConfig
import io.github.aalc.android.app.DebugUiState
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/**
 * Builds a self-contained feedback zip on the device:
 *
 *  - `description.txt`  user's description (or a placeholder when blank)
 *  - `metadata.json`    device/app/runtime state + log window info
 *  - `config.json`      current AALC configuration snapshot
 *  - `logs/nearby.log`  persistent logs around the click moment
 *
 * The "nearby" window is the [WINDOW_BEFORE_MS] before the click. If no
 * persistent line falls inside it (e.g. the store was just created), the
 * in-memory console tail is used as a fallback so the zip is never empty.
 */
object FeedbackExporter {
    const val WINDOW_BEFORE_MS = 15L * 60L * 1000L
    private const val MAX_KEPT_FEEDBACK_ZIPS = 20
    private const val FEEDBACK_DIR_NAME = "feedback"
    private const val ZIP_PREFIX = "aalc-feedback-"
    private val ISO_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd'T'HH:mm:ss.SSSXXX")
    private val FILE_STAMP_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyyMMdd-HHmmss")

    data class Artifact(
        val zipFile: File,
        val logLineCount: Int,
        val windowStartMs: Long,
        val windowEndMs: Long,
    )

    suspend fun create(
        context: Context,
        description: String,
        state: DebugUiState,
        configJson: String,
        logStore: AppLogStore = AppLogStore.get(context),
    ): Artifact = withContext(Dispatchers.IO) {
        createBlocking(context, description, state, configJson, logStore)
    }

    fun createBlocking(
        context: Context,
        description: String,
        state: DebugUiState,
        configJson: String,
        logStore: AppLogStore = AppLogStore.get(context),
    ): Artifact {
        val nowMs = System.currentTimeMillis()
        val windowStartMs = nowMs - WINDOW_BEFORE_MS
        val windowEndMs = nowMs

        val persistentLines = logStore.readWindow(windowStartMs, windowEndMs)
        val memoryWindowLines = state.logs
            .filter { it.epochMs in windowStartMs..windowEndMs }
            .map { AppLogStore.formatLine(it) }
        val fallbackTailLines = state.logs.takeLast(200).map { AppLogStore.formatLine(it) }

        val (logLines, logSource) = when {
            persistentLines.isNotEmpty() -> persistentLines to "persistent-window"
            memoryWindowLines.isNotEmpty() -> memoryWindowLines to "memory-window-fallback"
            fallbackTailLines.isNotEmpty() -> fallbackTailLines to "memory-tail-fallback"
            else -> emptyList<String>() to "none"
        }

        val feedbackDir = context.getExternalFilesDir(FEEDBACK_DIR_NAME)
            ?: File(context.filesDir, FEEDBACK_DIR_NAME)
        feedbackDir.mkdirs()

        val zone = ZoneId.systemDefault()
        val stamp = FILE_STAMP_FMT.format(Instant.ofEpochMilli(nowMs).atZone(zone))
        var zipFile = File(feedbackDir, "$ZIP_PREFIX$stamp.zip")
        var attempt = 1
        while (zipFile.exists()) {
            zipFile = File(feedbackDir, "$ZIP_PREFIX$stamp-$attempt.zip")
            attempt += 1
        }

        val descriptionText = description.trim().ifBlank { "(未填写问题描述)" }
        val metadata = buildMetadata(
            context = context,
            state = state,
            nowMs = nowMs,
            windowStartMs = windowStartMs,
            windowEndMs = windowEndMs,
            logLineCount = logLines.size,
            logSource = logSource,
        )
        val nearbyLogText = if (logLines.isEmpty()) {
            "(所选时间窗口内没有日志)\n"
        } else {
            logLines.joinToString(separator = "\n", postfix = "\n")
        }

        try {
            ZipOutputStream(FileOutputStream(zipFile).buffered()).use { zos ->
                writeEntry(zos, "description.txt", "$descriptionText\n")
                writeEntry(zos, "metadata.json", metadata.toString(2) + "\n")
                writeEntry(zos, "config.json", prettyJsonOrRaw(configJson))
                writeEntry(zos, "logs/nearby.log", nearbyLogText)
            }
        } catch (t: Throwable) {
            runCatching { zipFile.delete() }
            throw t
        }

        pruneOldFeedbackZips(feedbackDir, keepFile = zipFile)
        return Artifact(
            zipFile = zipFile,
            logLineCount = logLines.size,
            windowStartMs = windowStartMs,
            windowEndMs = windowEndMs,
        )
    }

    private fun buildMetadata(
        context: Context,
        state: DebugUiState,
        nowMs: Long,
        windowStartMs: Long,
        windowEndMs: Long,
        logLineCount: Int,
        logSource: String,
    ): JSONObject {
        val zone = ZoneId.systemDefault()
        return JSONObject().apply {
            put("generated_at", ISO_FMT.format(Instant.ofEpochMilli(nowMs).atZone(zone)))
            put("window_start", ISO_FMT.format(Instant.ofEpochMilli(windowStartMs).atZone(zone)))
            put("window_end", ISO_FMT.format(Instant.ofEpochMilli(windowEndMs).atZone(zone)))
            put("window_before_minutes", WINDOW_BEFORE_MS / 60_000L)
            put("log_line_count", logLineCount)
            put("log_source", logSource)
            put("app_version_name", BuildConfig.VERSION_NAME)
            put("app_version_code", BuildConfig.VERSION_CODE)
            put("package_name", context.packageName)
            put("manufacturer", Build.MANUFACTURER)
            put("model", Build.MODEL)
            put("android_release", Build.VERSION.RELEASE)
            put("sdk_int", Build.VERSION.SDK_INT)
            put("runtime_state", JSONObject().apply {
                put("privilege", state.privilege.name)
                put("shizuku_available", state.shizukuAvailable)
                put("connected", state.connected)
                put("display_id", state.displayId)
                put("display_width", state.displayWidth)
                put("display_height", state.displayHeight)
                put("core_loop_running", state.coreLoopRunning)
                put("active_task_id", state.activeTaskId ?: "")
                put("fsm_state", state.fsmState)
            })
        }
    }

    private fun prettyJsonOrRaw(raw: String): String {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) return "{}\n"
        return runCatching { JSONObject(trimmed).toString(2) + "\n" }.getOrDefault(trimmed + "\n")
    }

    private fun writeEntry(zos: ZipOutputStream, name: String, text: String) {
        val entry = ZipEntry(name).apply { time = 0L }
        zos.putNextEntry(entry)
        zos.write(text.toByteArray(Charsets.UTF_8))
        zos.closeEntry()
    }

    private fun pruneOldFeedbackZips(dir: File, keepFile: File) {
        runCatching {
            val zips = dir.listFiles { file ->
                file.isFile && file.name.startsWith(ZIP_PREFIX) && file.name.endsWith(".zip")
            }.orEmpty().sortedByDescending { it.lastModified() }
            zips.drop(MAX_KEPT_FEEDBACK_ZIPS).forEach { old ->
                if (old.absolutePath != keepFile.absolutePath) old.delete()
            }
        }
    }
}
