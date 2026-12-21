package io.github.aalc.android.app.data

import android.content.Context
import android.util.Log
import io.github.aalc.android.app.LogEntry
import java.io.BufferedWriter
import java.io.File
import java.io.FileOutputStream
import java.io.OutputStreamWriter
import java.time.Instant
import java.time.LocalDate
import java.time.LocalDateTime
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.time.format.DateTimeParseException

/**
 * Persistent, rolling log store backing the in-app log console.
 *
 * Every [LogEntry] shown in the console is appended as one UTF-8 line:
 *
 *   2026-12-20 22:30:44.123 I/daemon message
 *
 * Files live under `Android/data/<package>/files/logs/` (external files dir
 * when available, internal `files/logs` otherwise), so they survive process
 * death / device reboot and can be pulled with `adb pull` without root.
 *
 * Rotation policy:
 *  - one file per local day (`aalc-yyyy-MM-dd.log`)
 *  - a single `.1.log` backup per day once a file reaches 2 MiB
 *  - day files older than 7 days are pruned when the store is initialized
 */
class AppLogStore private constructor(context: Context) {

    private val lock = Any()
    private val logDir: File = resolveLogDir(context)

    private var currentFile: File? = null
    private var currentDate: String = ""
    private var writer: BufferedWriter? = null
    private var currentSize: Long = 0L

    init {
        synchronized(lock) {
            runCatching { pruneOldFilesLocked() }
        }
    }

    /** Appends [entry] to today's log file. Never throws into the logging caller. */
    fun append(entry: LogEntry) {
        runCatching {
            synchronized(lock) {
                val zone = ZoneId.systemDefault()
                val date = FILE_DATE_FMT.format(Instant.ofEpochMilli(entry.epochMs).atZone(zone))
                ensureOpenLocked(date)
                if (currentSize >= MAX_FILE_BYTES) {
                    rotateCurrentLocked()
                    ensureOpenLocked(date)
                }
                val out = writer ?: return
                val line = formatLine(entry)
                out.write(line)
                out.write("\n")
                out.flush()
                currentSize += line.toByteArray(Charsets.UTF_8).size + 1
            }
        }.onFailure { err ->
            // Do not route through DaemonClient.log() here: that would recurse.
            Log.w(TAG, "persist log failed: ${err.message}")
        }
    }

    /**
     * Returns persisted log lines whose embedded timestamp is in
     * `[startMs, endMs]`, in chronological file order.
     */
    fun readWindow(
        startMs: Long,
        endMs: Long,
        maxLines: Int = MAX_WINDOW_LINES,
    ): List<String> {
        if (startMs > endMs || maxLines <= 0) return emptyList()
        return runCatching {
            synchronized(lock) {
                runCatching { writer?.flush() }
                val zone = ZoneId.systemDefault()
                val startDate = Instant.ofEpochMilli(startMs).atZone(zone).toLocalDate()
                val endDate = Instant.ofEpochMilli(endMs).atZone(zone).toLocalDate()
                val files = logDir.listFiles { file ->
                    file.isFile && file.name.startsWith("$FILE_PREFIX-") && file.name.endsWith(".log")
                }.orEmpty().sortedBy { it.name }

                val out = ArrayList<String>()
                for (file in files) {
                    val date = dateFromFileName(file.name) ?: continue
                    if (date.isBefore(startDate) || date.isAfter(endDate)) continue
                    val reader = runCatching { file.bufferedReader(Charsets.UTF_8) }.getOrNull() ?: continue
                    try {
                        while (out.size < maxLines) {
                            val line = reader.readLine() ?: break
                            val timestampMs = parseTimestampMs(line) ?: continue
                            if (timestampMs < startMs || timestampMs > endMs) continue
                            out.add(line)
                        }
                    } catch (_: Throwable) {
                        // Skip a partially readable file and continue with the rest.
                    } finally {
                        runCatching { reader.close() }
                    }
                    if (out.size >= maxLines) break
                }
                out
            }
        }.getOrDefault(emptyList())
    }

    private fun ensureOpenLocked(date: String) {
        if (date == currentDate && writer != null) return
        closeWriterLocked()
        runCatching { logDir.mkdirs() }
        val file = File(logDir, "$FILE_PREFIX-$date.log")
        if (file.exists() && file.length() >= MAX_FILE_BYTES) {
            rotateFileLocked(file)
        }
        currentFile = file
        currentDate = date
        currentSize = file.length()
        writer = BufferedWriter(OutputStreamWriter(FileOutputStream(file, true), Charsets.UTF_8))
    }

    private fun rotateCurrentLocked() {
        val file = currentFile
        closeWriterLocked()
        if (file != null) rotateFileLocked(file)
        currentFile = null
        currentDate = ""
        currentSize = 0L
    }

    private fun rotateFileLocked(file: File) {
        val backup = File(file.parentFile, "${file.name.removeSuffix(".log")}.1.log")
        runCatching {
            if (backup.exists()) backup.delete()
            if (file.exists() && !file.renameTo(backup)) {
                file.delete()
            }
        }
    }

    private fun closeWriterLocked() {
        runCatching { writer?.flush() }
        runCatching { writer?.close() }
        writer = null
    }

    private fun pruneOldFilesLocked() {
        val cutoff = LocalDate.now().minusDays(RETENTION_DAYS)
        logDir.listFiles()?.forEach { file ->
            if (!file.isFile) return@forEach
            val date = dateFromFileName(file.name) ?: return@forEach
            if (date.isBefore(cutoff)) {
                runCatching { file.delete() }
            }
        }
    }

    /** Parses `aalc-yyyy-MM-dd.log` and `aalc-yyyy-MM-dd.1.log`. */
    private fun dateFromFileName(name: String): LocalDate? {
        if (!name.startsWith("$FILE_PREFIX-") || !name.endsWith(".log")) return null
        val datePart = name.removePrefix("$FILE_PREFIX-").substringBefore('.')
        return runCatching { LocalDate.parse(datePart, FILE_DATE_FMT) }.getOrNull()
    }

    private fun parseTimestampMs(line: String): Long? {
        if (line.length < TIMESTAMP_LEN) return null
        return try {
            LocalDateTime.parse(line.substring(0, TIMESTAMP_LEN), TIMESTAMP_FMT)
                .atZone(ZoneId.systemDefault())
                .toInstant()
                .toEpochMilli()
        } catch (_: DateTimeParseException) {
            null
        }
    }

    companion object {
        private const val TAG = "AppLogStore"
        private const val FILE_PREFIX = "aalc"
        private const val LOG_DIR_NAME = "logs"
        private const val RETENTION_DAYS = 7L
        private const val MAX_FILE_BYTES = 2L * 1024L * 1024L
        private const val MAX_WINDOW_LINES = 20_000
        private const val TIMESTAMP_LEN = 23 // yyyy-MM-dd HH:mm:ss.SSS
        private val FILE_DATE_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd")
        private val TIMESTAMP_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss.SSS")

        @Volatile
        private var instance: AppLogStore? = null

        fun get(context: Context): AppLogStore =
            instance ?: synchronized(this) {
                instance ?: AppLogStore(context.applicationContext).also { instance = it }
            }

        /** Directory where persistent logs are stored (created on demand). */
        fun resolveLogDir(context: Context): File {
            val base = context.getExternalFilesDir(LOG_DIR_NAME)
                ?: File(context.filesDir, LOG_DIR_NAME)
            runCatching { base.mkdirs() }
            return base
        }

        fun logDirPath(context: Context): String = resolveLogDir(context).absolutePath

        /** Formats an entry exactly like the persistent file does. */
        fun formatLine(entry: LogEntry): String {
            val timestamp = TIMESTAMP_FMT.format(
                Instant.ofEpochMilli(entry.epochMs).atZone(ZoneId.systemDefault()),
            )
            val flatMessage = entry.message
                .replace("\r\n", "\\n")
                .replace("\n", "\\n")
                .replace("\r", "\\n")
            return "$timestamp ${entry.level}/${entry.tag} $flatMessage"
        }
    }
}
