package io.github.aalc.android.app.data

import android.content.Context
import android.util.Log
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.withContext
import java.io.File
import java.util.zip.ZipInputStream

/**
 * Extracts lightweight UI-facing assets (`ui/sinner/ *.png` and `assets/theme_pack_list.json`)
 * from the APK-bundled `aalc_bundle.zip` into `context.filesDir/aalc` on startup so
 * the app displays all 12 Sinner portraits and 198 Theme Packs without any PC/adb setup.
 */
object BundledAssetsHelper {
    private const val TAG = "BundledAssetsHelper"
    private const val BUNDLE_ZIP_ASSET = "aalc_bundle.zip"
    private const val BUNDLE_SHA_ASSET = "aalc_bundle.sha256"
    private const val TARGET_SUBDIR = "aalc"
    private const val STAMP_FILE = ".bundle_sha256"
    private const val HOT_STAMP_FILE = ".hot_update_sha256"
    private const val THEME_PACK_REL = "assets/theme_pack_list.json"
    private const val RULES_REL = "assets/rules.json"
    private const val META_REL = "meta.json"

    private val _uiAssetsReady = MutableStateFlow(false)
    val uiAssetsReady: StateFlow<Boolean> = _uiAssetsReady.asStateFlow()

    private val _uiAssetsVersion = MutableStateFlow(0)
    val uiAssetsVersion: StateFlow<Int> = _uiAssetsVersion.asStateFlow()

    suspend fun ensureUiAssetsExtracted(context: Context): Boolean = withContext(Dispatchers.IO) {
        val appContext = context.applicationContext
        val targetRoot = File(appContext.filesDir, TARGET_SUBDIR)
        val stampFile = File(targetRoot, STAMP_FILE)
        val hotStampFile = File(targetRoot, HOT_STAMP_FILE)

        // If a newer hot-update has already been applied on top of this APK's bundle, keep it!
        val bundledSha = runCatching {
            appContext.assets.open(BUNDLE_SHA_ASSET).bufferedReader().use { it.readText().trim() }
        }.getOrNull()

        if (bundledSha.isNullOrEmpty()) {
            val alreadyPresent = hasRequiredUiFiles(targetRoot)
            _uiAssetsReady.value = alreadyPresent
            return@withContext alreadyPresent
        }

        val currentSha = runCatching {
            if (stampFile.exists()) stampFile.readText().trim() else ""
        }.getOrDefault("")

        if ((currentSha == bundledSha || hotStampFile.exists()) && hasRequiredUiFiles(targetRoot)) {
            _uiAssetsReady.value = true
            return@withContext true
        }

        val extracted = extractLightweightFromStream(
            targetRoot = targetRoot,
            streamProvider = { appContext.assets.open(BUNDLE_ZIP_ASSET).buffered() },
        ).also { ok ->
            if (ok) {
                runCatching { stampFile.writeText("$bundledSha\n") }
            }
        }

        val ready = extracted && hasRequiredUiFiles(targetRoot)
        _uiAssetsReady.value = ready
        if (ready) _uiAssetsVersion.value += 1
        ready
    }

    /**
     * Installs lightweight UI assets (`ui/sinner/ *.png`, `assets/theme_pack_list.json`,
     * `assets/rules.json`, `meta.json`) from a verified hot-update zip into `filesDir/aalc`.
     */
    suspend fun installUiOverlayFromZip(
        context: Context,
        zipFile: File,
        hotSha256: String,
    ): Boolean = withContext(Dispatchers.IO) {
        val appContext = context.applicationContext
        val targetRoot = File(appContext.filesDir, TARGET_SUBDIR)
        val ok = extractLightweightFromStream(
            targetRoot = targetRoot,
            streamProvider = { zipFile.inputStream().buffered() },
        )
        if (ok) {
            runCatching { File(targetRoot, HOT_STAMP_FILE).writeText("$hotSha256\n") }
            _uiAssetsReady.value = hasRequiredUiFiles(targetRoot)
            _uiAssetsVersion.value += 1
        }
        ok
    }

    private fun extractLightweightFromStream(
        targetRoot: File,
        streamProvider: () -> java.io.InputStream,
    ): Boolean = runCatching {
        targetRoot.mkdirs()
        val canonicalRoot = targetRoot.canonicalPath
        streamProvider().use { rawStream ->
            ZipInputStream(rawStream).use { zis ->
                val buf = ByteArray(32 * 1024)
                while (true) {
                    val entry = zis.nextEntry ?: break
                    val name = entry.name.replace('\\', '/')
                    if (!entry.isDirectory && isLightweightUiEntry(name)) {
                        val outFile = File(targetRoot, name)
                        val canonicalOut = outFile.canonicalPath
                        if (canonicalOut.startsWith(canonicalRoot + File.separator)) {
                            outFile.parentFile?.mkdirs()
                            val tmpFile = File(outFile.parentFile, "${outFile.name}.tmp")
                            tmpFile.outputStream().buffered().use { out ->
                                while (true) {
                                    val n = zis.read(buf)
                                    if (n <= 0) break
                                    out.write(buf, 0, n)
                                }
                            }
                            if (!tmpFile.renameTo(outFile)) {
                                tmpFile.copyTo(outFile, overwrite = true)
                                tmpFile.delete()
                            }
                        }
                    }
                    zis.closeEntry()
                }
            }
        }
        true
    }.onFailure { err ->
        Log.w(TAG, "Failed to extract lightweight UI assets", err)
    }.getOrDefault(false)

    private fun isLightweightUiEntry(entryName: String): Boolean {
        if (entryName == THEME_PACK_REL || entryName == RULES_REL || entryName == META_REL) return true
        return entryName.startsWith("ui/sinner/") && entryName.endsWith(".png")
    }

    private fun hasRequiredUiFiles(targetRoot: File): Boolean {
        val themePackFile = File(targetRoot, THEME_PACK_REL)
        val firstPortrait = File(targetRoot, "ui/sinner/sinner_01.png")
        return themePackFile.exists() && firstPortrait.exists()
    }
}
