package io.github.aalc.android.daemon

import android.content.Context
import android.os.ParcelFileDescriptor
import android.util.Log
import java.io.File
import java.io.FileInputStream
import java.net.URI
import java.util.zip.ZipFile

/**
 * Zero-PC resource bootstrap.
 *
 * AALC's native core needs `assets/anchors.json`, `assets/sprites/<theme>/<locale>/`
 * and the `models/` ONNX files on disk (`/data/local/tmp/aalc` by default).
 * `adb push` after every asset refresh made a friend's phone impossible to set
 * up, so the release build packs the whole resource tree into the APK as
 *
 * ```
 * assets/aalc_bundle.sha256   "<sha256 of aalc_bundle.zip>"
 * assets/aalc_bundle.zip      <the resource tree, paths relative to resourceDir>
 * ```
 *
 * and this extractor unpacks it into `resourceDir` the first time the native
 * handle is created.
 *
 * Properties this must keep:
 *
 *  * **idempotent and cheap** — every call after the first one costs a cached
 *    comparison (0 ms), so the vision/task/loop entry points can all call it.
 *  * **opt-in** — a dev APK without the two entries simply logs a debug note and
 *    leaves an existing `/data/local/tmp/aalc` untouched.
 *  * **safe** — the bundle is untrusted-ish input from a zip, so every entry is
 *    `canonicalPath`-checked (ZipSlip) before it is written.
 */
object BundledAssetExtractor {

    private const val TAG = "AalcBundle"

    /** Where the resource tree is nested inside the APK. */
    private const val BUNDLE_SHA_ENTRY = "assets/aalc_bundle.sha256"
    private const val BUNDLE_ZIP_ENTRY = "assets/aalc_bundle.zip"

    /** Marker written into `resourceDir` once a bundle version was extracted. */
    private const val SHA_MARKER = ".bundle_sha256"
    /** Marker written when an over-the-air hot-update was overlaid on top of the APK bundle. */
    private const val HOT_SHA_MARKER = ".hot_update_sha256"

    /** Files that must exist before the extraction counts as complete. */
    private val REQUIRED_FILES = listOf(
        "assets/anchors.json",
        "models/ch_PP-OCRv4_det_infer.onnx",
    )

    private val lock = Any()

    /** Last verified (dir, apk, sha) triple: the per-call fast path. */
    @Volatile
    private var verified: Verified? = null

    private data class Verified(
        val dir: String,
        val apkPath: String,
        val apkStamp: Long,
        val sha: String,
    )

    /**
     * Ensures [targetDirPath] holds the resource bundle shipped in this APK.
     *
     * @return true when the directory is ready (freshly extracted or already
     *         up to date); false when there is no bundle (dev build) or the
     *         extraction failed - callers keep working with whatever is on disk.
     */
    fun ensureExtracted(context: Context?, targetDirPath: String): Boolean {
        val dirPath = targetDirPath.trim()
        if (dirPath.isEmpty()) return false

        val apkPath = resolveApkPath(context)
        if (apkPath == null) {
            Log.d(TAG, "APK path unavailable; keeping $dirPath as-is")
            return false
        }
        val apkFile = File(apkPath)
        val stamp = apkFile.length() * 31 + apkFile.lastModified()

        verified?.let { if (it.dir == dirPath && it.apkPath == apkPath && it.apkStamp == stamp) return true }

        synchronized(lock) {
            verified?.let {
                if (it.dir == dirPath && it.apkPath == apkPath && it.apkStamp == stamp) return true
            }
            return try {
                extract(apkPath, stamp, dirPath)
            } catch (t: Throwable) {
                // Never fail a task start because an optional bundle is broken.
                Log.w(TAG, "bundled resource extraction failed; using $dirPath as-is", t)
                false
            }
        }
    }

    // ------------------------------------------------------------------
    // internals
    // ------------------------------------------------------------------

    private fun extract(apkPath: String, stamp: Long, dirPath: String): Boolean {
        val targetDir = File(dirPath)

        ZipFile(apkPath).use { apk ->
            val shaEntry = apk.getEntry(BUNDLE_SHA_ENTRY)
            val zipEntry = apk.getEntry(BUNDLE_ZIP_ENTRY)
            if (shaEntry == null || zipEntry == null) {
                Log.d(
                    TAG,
                    "no assets/aalc_bundle.zip in this APK (dev build?); keeping $dirPath as-is",
                )
                return false
            }

            val sha = apk.getInputStream(shaEntry).use { it.readBytes().toString(Charsets.UTF_8) }
                .trim()
            if (sha.isEmpty()) {
                Log.w(TAG, "assets/aalc_bundle.sha256 is empty; skipping extraction")
                return false
            }

            val marker = File(targetDir, SHA_MARKER)
            if (readMarker(marker) == sha && requiredFilesPresent(targetDir)) {
                verified = Verified(dirPath, apkPath, stamp, sha)
                Log.d(TAG, "bundled resources up to date in $dirPath (${sha.take(12)}…)")
                return true
            }

            if (!targetDir.isDirectory && !targetDir.mkdirs()) {
                Log.w(TAG, "cannot create $dirPath; skipping extraction")
                return false
            }

            val startedNs = System.nanoTime()
            val unpacked = File.createTempFile("aalc_bundle", ".zip", targetDir)
            try {
                apk.getInputStream(zipEntry).use { input ->
                    unpacked.outputStream().use { output -> input.copyTo(output) }
                }

                var files = 0
                ZipFile(unpacked).use { bundle ->
                    val root = targetDir.canonicalPath + File.separator
                    for (entry in bundle.entries()) {
                        if (entry.isDirectory) continue
                        val outFile = File(targetDir, entry.name)
                        if (!outFile.canonicalPath.startsWith(root)) {
                            Log.w(TAG, "skipping unsafe bundle entry '${entry.name}'")
                            continue
                        }
                        val parent = outFile.parentFile
                        if (parent != null && !parent.isDirectory && !parent.mkdirs()) {
                            Log.w(TAG, "cannot create ${parent.path}; skipping '${entry.name}'")
                            continue
                        }
                        bundle.getInputStream(entry).use { input ->
                            outFile.outputStream().use { output -> input.copyTo(output) }
                        }
                        // The daemon runs as the shell UID and the game-facing
                        // files are only ever read: world-readable is enough.
                        outFile.setReadable(true, false)
                        files++
                    }
                }

                marker.writeText(sha)
                marker.setReadable(true, false)
                // A freshly installed APK bundle supersedes older hot-updates.
                File(targetDir, HOT_SHA_MARKER).delete()
                val elapsedMs = (System.nanoTime() - startedNs) / 1_000_000
                verified = Verified(dirPath, apkPath, stamp, sha)
                Log.i(
                    TAG,
                    "extracted $files bundled resource files into $dirPath " +
                        "in ${elapsedMs}ms (${sha.take(12)}…)",
                )
                return true
            } finally {
                if (unpacked.exists() && !unpacked.delete()) {
                    Log.d(TAG, "could not remove temporary bundle ${unpacked.path}")
                }
            }
        }
    }

    /**
     * Extracts a verified hot-update zip transferred over Binder (`ParcelFileDescriptor`)
     * into [targetDirPath]. When [isLite] is true, base models from the APK bundle are ensured
     * first (if missing) and `models/` entries are left untouched.
     */
    fun installFromFd(
        context: Context?,
        zipFd: ParcelFileDescriptor,
        targetDirPath: String,
        sha256: String,
        isLite: Boolean,
    ): Boolean {
        val dirPath = targetDirPath.trim()
        if (dirPath.isEmpty()) return false

        if (isLite) {
            // Make sure base ONNX models from the APK are already on disk before applying a lite overlay.
            ensureExtracted(context, dirPath)
        }

        synchronized(lock) {
            val targetDir = File(dirPath)
            if (!targetDir.isDirectory && !targetDir.mkdirs()) {
                Log.w(TAG, "cannot create $dirPath for hot-update")
                return false
            }

            val startedNs = System.nanoTime()
            val tmpZip = File.createTempFile("aalc_hot_update", ".zip", targetDir)
            try {
                FileInputStream(zipFd.fileDescriptor).use { input ->
                    tmpZip.outputStream().use { output -> input.copyTo(output) }
                }

                var files = 0
                ZipFile(tmpZip).use { bundle ->
                    val root = targetDir.canonicalPath + File.separator
                    for (entry in bundle.entries()) {
                        if (entry.isDirectory) continue
                        val entryName = entry.name.replace('\\', '/')
                        if (isLite && entryName.startsWith("models/")) continue
                        val outFile = File(targetDir, entryName)
                        if (!outFile.canonicalPath.startsWith(root)) {
                            Log.w(TAG, "skipping unsafe hot-update entry '$entryName'")
                            continue
                        }
                        val parent = outFile.parentFile
                        if (parent != null && !parent.isDirectory && !parent.mkdirs()) {
                            Log.w(TAG, "cannot create ${parent.path}; skipping '$entryName'")
                            continue
                        }
                        val staging = File(parent, "${outFile.name}.tmp")
                        bundle.getInputStream(entry).use { input ->
                            staging.outputStream().use { output -> input.copyTo(output) }
                        }
                        staging.setReadable(true, false)
                        if (!staging.renameTo(outFile)) {
                            staging.copyTo(outFile, overwrite = true)
                            staging.delete()
                        }
                        outFile.setReadable(true, false)
                        files++
                    }
                }

                val hotMarker = File(targetDir, HOT_SHA_MARKER)
                hotMarker.writeText(sha256.trim())
                hotMarker.setReadable(true, false)

                val elapsedMs = (System.nanoTime() - startedNs) / 1_000_000
                Log.i(
                    TAG,
                    "installed ${if (isLite) "lite" else "full"} hot-update ($files files) " +
                        "into $dirPath in ${elapsedMs}ms (${sha256.take(12)}…)",
                )
                return files > 0
            } catch (t: Throwable) {
                Log.w(TAG, "hot-update extraction failed for $dirPath", t)
                return false
            } finally {
                if (tmpZip.exists()) tmpZip.delete()
            }
        }
    }

    private fun readMarker(marker: File): String? = try {
        if (marker.isFile) marker.readText().trim().ifEmpty { null } else null
    } catch (t: Throwable) {
        Log.d(TAG, "cannot read ${marker.path}: ${t.message}")
        null
    }

    private fun requiredFilesPresent(targetDir: File): Boolean =
        REQUIRED_FILES.all { path ->
            val file = File(targetDir, path)
            file.isFile && file.length() > 0L
        }

    /**
     * `packageCodePath` first, then `applicationInfo.sourceDir`, then this
     * class' own code source (covers a Shizuku user service whose Context is
     * incomplete).
     */
    private fun resolveApkPath(context: Context?): String? {
        context?.packageCodePath?.let { path ->
            if (path.isNotBlank() && File(path).isFile) return path
        }
        context?.applicationInfo?.sourceDir?.let { path ->
            if (path.isNotBlank() && File(path).isFile) return path
        }
        val fromClass = try {
            javaClass.protectionDomain?.codeSource?.location?.path
        } catch (t: Throwable) {
            null
        }
        if (!fromClass.isNullOrBlank()) {
            val path = try {
                if (fromClass.startsWith("file:")) URI(fromClass).path else fromClass
            } catch (t: Throwable) {
                null
            }
            if (path != null && File(path).isFile) return path
        }
        return null
    }
}
