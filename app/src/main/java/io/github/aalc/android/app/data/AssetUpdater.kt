package io.github.aalc.android.app.data

import android.content.Context
import android.util.Log
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest

data class LocalAssetInfo(
    val upstreamCommit: String = "",
    val upstreamSubject: String = "",
    val generatedAt: String = "",
    val installedSha256: String = "",
    val modelsSha256: String = "",
    val hasPendingDaemonSync: Boolean = false,
)

data class RemoteAssetPackage(
    val filename: String,
    val url: String,
    val sha256: String,
    val size: Long,
    val files: Int,
)

data class RemoteAssetManifest(
    val schemaVersion: Int,
    val upstreamRepo: String,
    val upstreamCommit: String,
    val upstreamSubject: String,
    val upstreamVersion: String,
    val builtAtUtc: String,
    val modelsSha256: String,
    val lite: RemoteAssetPackage,
    val full: RemoteAssetPackage,
)

sealed interface HotUpdateState {
    data object Idle : HotUpdateState
    data object Checking : HotUpdateState
    data class UpToDate(val manifest: RemoteAssetManifest) : HotUpdateState
    data class Available(
        val manifest: RemoteAssetManifest,
        val needsFullBundle: Boolean,
    ) : HotUpdateState
    data class Downloading(
        val packageLabel: String,
        val downloadedBytes: Long,
        val totalBytes: Long,
    ) : HotUpdateState
    data class Installing(val message: String) : HotUpdateState
    data class Success(val message: String, val daemonSynced: Boolean) : HotUpdateState
    data class Error(val message: String) : HotUpdateState
}

/**
 * In-app hot-updater for Layer 1 (templates/anchors/sprites/portraits/ONNX models)
 * and Layer 2 (data-driven `assets/rules.json` & `assets/theme_pack_list.json`).
 *
 * Consumes `manifest.json` published by `.github/workflows/sync-upstream-assets.yml`
 * on the repository's rolling `assets-latest` GitHub Release (no separate sub-repo needed).
 */
class AssetUpdater(private val context: Context) {

    companion object {
        private const val TAG = "AssetUpdater"
        private const val SUBDIR = "aalc"
        private const val PENDING_ZIP = "pending_daemon_update.zip"
        private const val PENDING_META = ".pending_daemon_meta.json"
        private const val MODELS_SHA_FILE = ".models_sha256"
        private const val HOT_SHA_FILE = ".hot_update_sha256"
        private const val CONNECT_TIMEOUT_MS = 15_000
        private const val READ_TIMEOUT_MS = 30_000

        @Volatile
        private var instance: AssetUpdater? = null

        fun get(context: Context): AssetUpdater =
            instance ?: synchronized(this) {
                instance ?: AssetUpdater(context.applicationContext).also { instance = it }
            }
    }

    private val appContext = context.applicationContext
    private val localRoot = File(appContext.filesDir, SUBDIR)

    private val _localInfo = MutableStateFlow(readLocalInfoSync())
    val localInfo: StateFlow<LocalAssetInfo> = _localInfo.asStateFlow()

    private val _updateState = MutableStateFlow<HotUpdateState>(HotUpdateState.Idle)
    val updateState: StateFlow<HotUpdateState> = _updateState.asStateFlow()

    fun refreshLocalInfo() {
        _localInfo.value = readLocalInfoSync()
    }

    fun readLocalInfoSync(): LocalAssetInfo {
        val metaFile = File(localRoot, "meta.json")
        var commit = ""
        var subject = ""
        var generatedAt = ""
        if (metaFile.isFile) {
            runCatching {
                val root = JSONObject(metaFile.readText())
                generatedAt = root.optString("generated_at", "")
                val upstream = root.optJSONObject("upstream")
                if (upstream != null) {
                    commit = upstream.optString("rev", "")
                    subject = upstream.optString("head_subject", "")
                }
            }
        }
        val installedSha = readTrimmed(File(localRoot, HOT_SHA_FILE))
            .ifBlank { readTrimmed(File(localRoot, ".bundle_sha256")) }
        val modelsSha = readTrimmed(File(localRoot, MODELS_SHA_FILE))
        val pending = File(localRoot, PENDING_ZIP).isFile
        return LocalAssetInfo(
            upstreamCommit = commit,
            upstreamSubject = subject,
            generatedAt = generatedAt,
            installedSha256 = installedSha,
            modelsSha256 = modelsSha,
            hasPendingDaemonSync = pending,
        )
    }

    suspend fun checkForUpdate(
        manifestUrl: String,
        mirrorPrefix: String,
    ): RemoteAssetManifest? = withContext(Dispatchers.IO) {
        val trimmedUrl = manifestUrl.trim()
        if (trimmedUrl.isEmpty()) {
            _updateState.value = HotUpdateState.Error("请先填写 manifest.json 订阅地址")
            return@withContext null
        }

        _updateState.value = HotUpdateState.Checking
        val local = readLocalInfoSync()
        _localInfo.value = local

        val effectiveUrl = applyMirrorPrefix(trimmedUrl, mirrorPrefix)
        runCatching {
            val rawText = httpGetText(effectiveUrl)
            val manifest = parseManifest(rawText, trimmedUrl)
            val sameCommit = local.upstreamCommit.isNotBlank() &&
                manifest.upstreamCommit.equals(local.upstreamCommit, ignoreCase = true)
            val sameSha = local.installedSha256.isNotBlank() &&
                (local.installedSha256.equals(manifest.lite.sha256, ignoreCase = true) ||
                    local.installedSha256.equals(manifest.full.sha256, ignoreCase = true))

            if (sameCommit || sameSha) {
                _updateState.value = HotUpdateState.UpToDate(manifest)
            } else {
                val needsFull = local.modelsSha256.isNotBlank() &&
                    manifest.modelsSha256.isNotBlank() &&
                    !local.modelsSha256.equals(manifest.modelsSha256, ignoreCase = true)
                _updateState.value = HotUpdateState.Available(manifest, needsFull)
            }
            manifest
        }.onFailure { err ->
            Log.w(TAG, "Check update failed from $effectiveUrl", err)
            _updateState.value = HotUpdateState.Error("检查更新失败：${err.message ?: err.javaClass.simpleName}")
        }.getOrNull()
    }

    /**
     * Downloads, SHA-256 verifies, installs UI overlay immediately, and either pushes
     * to the Shizuku daemon now or stages `pending_daemon_update.zip` for the next connect.
     */
    suspend fun downloadAndInstall(
        manifest: RemoteAssetManifest,
        mirrorPrefix: String,
        forceFull: Boolean = false,
        onUiAssetsUpdated: () -> Unit,
        onPushToDaemon: suspend (zipFile: File, sha256: String, isLite: Boolean) -> Boolean,
    ): Boolean = withContext(Dispatchers.IO) {
        val local = readLocalInfoSync()
        val useFull = forceFull || (
            local.modelsSha256.isNotBlank() &&
                manifest.modelsSha256.isNotBlank() &&
                !local.modelsSha256.equals(manifest.modelsSha256, ignoreCase = true)
            )
        val pkg = if (useFull) manifest.full else manifest.lite
        val isLite = !useFull
        val label = if (isLite) "轻量资源+规则包" else "全量资源+模型包"

        val downloadUrl = applyMirrorPrefix(pkg.url, mirrorPrefix)
        val partFile = File(appContext.cacheDir, "aalc_update.zip.part")
        val stagedFile = File(localRoot, PENDING_ZIP)

        return@withContext runCatching {
            localRoot.mkdirs()
            partFile.delete()

            val digestHex = httpDownloadWithSha256(downloadUrl, partFile, pkg.size) { got, total ->
                _updateState.value = HotUpdateState.Downloading(label, got, total)
            }

            if (pkg.sha256.isNotBlank() && !digestHex.equals(pkg.sha256, ignoreCase = true)) {
                partFile.delete()
                error("SHA-256 校验失败（期望 ${pkg.sha256.take(12)}，实际 ${digestHex.take(12)}）")
            }

            _updateState.value = HotUpdateState.Installing("正在应用 UI 头像、卡包权重与规则表…")
            if (stagedFile.exists()) stagedFile.delete()
            if (!partFile.renameTo(stagedFile)) {
                partFile.copyTo(stagedFile, overwrite = true)
                partFile.delete()
            }

            val uiOk = BundledAssetsHelper.installUiOverlayFromZip(
                context = appContext,
                zipFile = stagedFile,
                hotSha256 = digestHex,
            )
            if (!uiOk) {
                error("解压轻量 UI 资源失败")
            }

            if (manifest.modelsSha256.isNotBlank() && (!isLite || local.modelsSha256.isBlank())) {
                File(localRoot, MODELS_SHA_FILE).writeText("${manifest.modelsSha256}\n")
            }

            // Record pending daemon sync metadata so reconnect can apply it automatically if daemon is offline now.
            val pendingMeta = JSONObject().apply {
                put("sha256", digestHex)
                put("is_lite", isLite)
                put("upstream_commit", manifest.upstreamCommit)
            }
            File(localRoot, PENDING_META).writeText(pendingMeta.toString())

            onUiAssetsUpdated()

            _updateState.value = HotUpdateState.Installing("正在同步模板与规则到 Shizuku 守护进程…")
            val daemonSynced = runCatching {
                onPushToDaemon(stagedFile, digestHex, isLite)
            }.getOrDefault(false)

            if (daemonSynced) {
                stagedFile.delete()
                File(localRoot, PENDING_META).delete()
            }

            _localInfo.value = readLocalInfoSync()
            val shortRev = manifest.upstreamCommit.take(8).ifBlank { digestHex.take(8) }
            val msg = if (daemonSynced) {
                "热更新完成（上游 $shortRev，$label），运行时模板与规则已生效"
            } else {
                "UI 资源与规则已更新（上游 $shortRev）；连接 Shizuku 后将自动同步到后台引擎"
            }
            _updateState.value = HotUpdateState.Success(msg, daemonSynced)
            true
        }.onFailure { err ->
            partFile.delete()
            Log.w(TAG, "Hot-update install failed", err)
            _updateState.value = HotUpdateState.Error("更新失败：${err.message ?: err.javaClass.simpleName}")
        }.getOrDefault(false)
    }

    /**
     * Called automatically after Shizuku daemon connects so any offline-downloaded update
     * is immediately synced to `/data/local/tmp/aalc`.
     */
    suspend fun flushPendingDaemonUpdate(
        onPushToDaemon: suspend (zipFile: File, sha256: String, isLite: Boolean) -> Boolean,
    ): Boolean = withContext(Dispatchers.IO) {
        val stagedFile = File(localRoot, PENDING_ZIP)
        val metaFile = File(localRoot, PENDING_META)
        if (!stagedFile.isFile || !metaFile.isFile) return@withContext false

        val meta = runCatching { JSONObject(metaFile.readText()) }.getOrNull() ?: return@withContext false
        val sha = meta.optString("sha256", "")
        val isLite = meta.optBoolean("is_lite", true)
        val ok = runCatching { onPushToDaemon(stagedFile, sha, isLite) }.getOrDefault(false)
        if (ok) {
            stagedFile.delete()
            metaFile.delete()
            _localInfo.value = readLocalInfoSync()
        }
        ok
    }

    private fun parseManifest(rawText: String, manifestUrl: String): RemoteAssetManifest {
        val root = JSONObject(rawText)
        val baseUrl = manifestUrl.substringBeforeLast('/', "")
        fun parsePkg(key: String): RemoteAssetPackage {
            val obj = root.getJSONObject(key)
            val filename = obj.getString("filename")
            val rawUrl = obj.optString("url", filename)
            val resolvedUrl = if (rawUrl.startsWith("http://") || rawUrl.startsWith("https://")) {
                rawUrl
            } else if (baseUrl.isNotBlank()) {
                "$baseUrl/$rawUrl"
            } else {
                rawUrl
            }
            return RemoteAssetPackage(
                filename = filename,
                url = resolvedUrl,
                sha256 = obj.optString("sha256", ""),
                size = obj.optLong("size", 0L),
                files = obj.optInt("files", 0),
            )
        }
        return RemoteAssetManifest(
            schemaVersion = root.optInt("schema_version", 1),
            upstreamRepo = root.optString("upstream_repo", "KIYI671/AhabAssistantLimbusCompany"),
            upstreamCommit = root.optString("upstream_commit", ""),
            upstreamSubject = root.optString("upstream_subject", ""),
            upstreamVersion = root.optString("upstream_version", ""),
            builtAtUtc = root.optString("built_at_utc", ""),
            modelsSha256 = root.optString("models_sha256", ""),
            lite = parsePkg("lite"),
            full = parsePkg("full"),
        )
    }

    private fun applyMirrorPrefix(url: String, mirrorPrefix: String): String {
        val prefix = mirrorPrefix.trim()
        if (prefix.isEmpty()) return url
        if (!url.startsWith("https://github.com/") && !url.startsWith("https://raw.githubusercontent.com/")) {
            return url
        }
        val normalized = if (prefix.endsWith("/")) prefix else "$prefix/"
        return normalized + url
    }

    private fun openConnection(rawUrl: String): HttpURLConnection {
        var current = rawUrl
        repeat(6) {
            val conn = (URL(current).openConnection() as HttpURLConnection).apply {
                connectTimeout = CONNECT_TIMEOUT_MS
                readTimeout = READ_TIMEOUT_MS
                instanceFollowRedirects = true
                setRequestProperty("User-Agent", "AALC-Android-Updater/1.0")
            }
            val code = conn.responseCode
            if (code in 301..308) {
                val loc = conn.getHeaderField("Location")
                conn.disconnect()
                if (loc.isNullOrBlank()) error("HTTP $code 重定向缺少 Location")
                current = URL(URL(current), loc).toString()
            } else if (code in 200..299) {
                return conn
            } else {
                val errBody = runCatching { conn.errorStream?.bufferedReader()?.readText()?.take(160) }.getOrNull()
                conn.disconnect()
                error("HTTP $code${if (!errBody.isNullOrBlank()) ": $errBody" else ""}")
            }
        }
        error("重定向次数过多")
    }

    private fun httpGetText(rawUrl: String): String {
        val conn = openConnection(rawUrl)
        return try {
            conn.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
        } finally {
            conn.disconnect()
        }
    }

    private fun httpDownloadWithSha256(
        rawUrl: String,
        dest: File,
        expectedSize: Long,
        onProgress: (downloaded: Long, total: Long) -> Unit,
    ): String {
        val conn = openConnection(rawUrl)
        return try {
            val total = conn.contentLengthLong.takeIf { it > 0 } ?: expectedSize
            val digest = MessageDigest.getInstance("SHA-256")
            val buf = ByteArray(32 * 1024)
            var downloaded = 0L
            var lastEmit = 0L
            onProgress(0L, total)
            conn.inputStream.buffered().use { input ->
                dest.outputStream().buffered().use { out ->
                    while (true) {
                        val n = input.read(buf)
                        if (n <= 0) break
                        out.write(buf, 0, n)
                        digest.update(buf, 0, n)
                        downloaded += n
                        val now = System.currentTimeMillis()
                        if (now - lastEmit >= 120L) {
                            lastEmit = now
                            onProgress(downloaded, total)
                        }
                    }
                }
            }
            onProgress(downloaded, total)
            digest.digest().joinToString("") { "%02x".format(it) }
        } finally {
            conn.disconnect()
        }
    }

    private fun readTrimmed(file: File): String =
        runCatching { if (file.isFile) file.readText().trim() else "" }.getOrDefault("")
}
