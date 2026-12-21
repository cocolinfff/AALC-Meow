package io.github.aalc.android.app.ui.screens

import android.view.KeyEvent
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.BugReport
import androidx.compose.material.icons.rounded.CloudDownload
import androidx.compose.material.icons.rounded.ContentCopy
import androidx.compose.material.icons.rounded.DeleteSweep
import androidx.compose.material.icons.rounded.DisplaySettings
import androidx.compose.material.icons.rounded.Terminal
import androidx.compose.material3.Button
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import io.github.aalc.android.app.DaemonClient
import io.github.aalc.android.app.DebugUiState
import io.github.aalc.android.app.LogEntry
import io.github.aalc.android.app.data.AppLogStore
import io.github.aalc.android.app.data.AssetUpdater
import io.github.aalc.android.app.data.FeedbackExporter
import io.github.aalc.android.app.data.FeedbackShare
import io.github.aalc.android.app.data.HotUpdateState
import io.github.aalc.android.app.model.AalcConfig
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.rememberCoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import io.github.aalc.android.app.ui.components.IntStepperRow
import io.github.aalc.android.app.ui.components.SectionCard
import io.github.aalc.android.app.ui.components.SettingSwitchRow
import io.github.aalc.android.app.ui.theme.AalcTheme
import io.github.aalc.android.ipc.DaemonConstants

@Composable
fun ToolsSettingsScreen(
    state: DebugUiState,
    config: AalcConfig,
    client: DaemonClient,
    assetUpdater: AssetUpdater,
    onUpdateConfig: ((AalcConfig) -> AalcConfig) -> Unit,
    onReloadThemePacks: () -> Unit,
    onPushUpdateToDaemon: suspend (java.io.File, String, Boolean) -> Boolean,
    configToJson: (AalcConfig) -> String,
    modifier: Modifier = Modifier,
) {
    var tapX by remember { mutableStateOf("640") }
    var tapY by remember { mutableStateOf("360") }
    var logFilter by remember { mutableStateOf("ALL") }
    var feedbackDescription by rememberSaveable { mutableStateOf("") }
    var feedbackBusy by remember { mutableStateOf(false) }
    var feedbackMessage by remember { mutableStateOf<String?>(null) }
    var feedbackSuccess by remember { mutableStateOf(false) }
    var feedbackZip by remember { mutableStateOf<File?>(null) }
    val updaterScope = rememberCoroutineScope()
    val feedbackScope = rememberCoroutineScope()
    val context = LocalContext.current
    val localAssetInfo by assetUpdater.localInfo.collectAsState()
    val hotUpdateState by assetUpdater.updateState.collectAsState()
    val colors = AalcTheme.colors

    val clipboard = LocalClipboardManager.current
    val resultScroll = rememberScrollState()
    val logScroll = rememberScrollState()

    val filteredLogs = remember(state.logs, logFilter) {
        when (logFilter) {
            "I" -> state.logs.filter { it.level == "I" }
            "W" -> state.logs.filter { it.level == "W" }
            "E" -> state.logs.filter { it.level == "E" }
            else -> state.logs
        }
    }

    LaunchedEffect(state.visionResult) { resultScroll.scrollTo(0) }
    LaunchedEffect(filteredLogs.size) { logScroll.scrollTo(logScroll.maxValue) }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(12.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        // 1. Shizuku & Virtual Display Settings
        item {
            SectionCard(
                title = "连接与虚拟屏设置",
                subtitle = "Shizuku 权限通道、虚拟屏分辨率与全局运行参数",
                icon = Icons.Rounded.DisplaySettings,
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Button(
                        onClick = client::connectShizuku,
                        enabled = !state.connected && !state.connecting,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(if (state.shizukuAvailable) "连接 Shizuku" else "请求 Shizuku 权限", maxLines = 1)
                    }
                    OutlinedButton(
                        onClick = client::disconnect,
                        enabled = state.connected || state.connecting,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(if (state.connecting) "取消连接" else "断开连接", maxLines = 1)
                    }
                }

                Text("虚拟屏分辨率预设", style = MaterialTheme.typography.bodyMedium)
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    val is720p = config.displayWidth == 1280 && config.displayHeight == 720
                    val is1080p = config.displayWidth == 1920 && config.displayHeight == 1080
                    FilterChip(
                        selected = is720p,
                        onClick = {
                            onUpdateConfig { it.copy(displayWidth = 1280, displayHeight = 720, displayDpi = 240) }
                        },
                        label = { Text("1280×720@240dpi") },
                    )
                    FilterChip(
                        selected = is1080p,
                        onClick = {
                            onUpdateConfig { it.copy(displayWidth = 1920, displayHeight = 1080, displayDpi = 320) }
                        },
                        label = { Text("1920×1080@320dpi") },
                    )
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    OutlinedButton(
                        onClick = {
                            client.initVirtualDisplay(config.displayWidth, config.displayHeight, config.displayDpi)
                        },
                        enabled = state.connected,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("创建虚拟屏", maxLines = 1)
                    }
                    Button(
                        onClick = { client.launchGame(config.gamePackage.trim()) },
                        enabled = state.connected && state.displayId >= 0 && config.gamePackage.isNotBlank(),
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("拉起目标游戏", maxLines = 1)
                    }
                }

                OutlinedTextField(
                    value = config.gamePackage,
                    onValueChange = { pkg -> onUpdateConfig { it.copy(gamePackage = pkg) } },
                    label = { Text("目标游戏包名") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )

                OutlinedTextField(
                    value = config.resourceDir,
                    onValueChange = { dir -> onUpdateConfig { it.copy(resourceDir = dir) } },
                    label = { Text("资源目录 (anchors.json + models/)") },
                    trailingIcon = {
                        TextButton(onClick = onReloadThemePacks) { Text("重载") }
                    },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )

                HorizontalDivider(color = colors.cardBorder)

                IntStepperRow(
                    title = "截图间隔 (screenshot_interval)",
                    value = config.screenshotIntervalMs,
                    range = 100..5000,
                    valueFormatter = { "${it} ms" },
                    onValueChange = { v -> onUpdateConfig { it.copy(screenshotIntervalMs = v) } },
                )
                IntStepperRow(
                    title = "卡死超时 (task_stall_timeout)",
                    value = config.taskStallTimeoutSec,
                    range = 30..1800,
                    valueFormatter = { "${it} s" },
                    onValueChange = { v -> onUpdateConfig { it.copy(taskStallTimeoutSec = v) } },
                )
                SettingSwitchRow(
                    title = "周四自动困难镜牢 (auto_hard_mirror)",
                    checked = config.autoHardMirrorThursday,
                    onCheckedChange = { v -> onUpdateConfig { it.copy(autoHardMirrorThursday = v) } },
                )
                SettingSwitchRow(
                    title = "防息屏 (Keep Screen On)",
                    checked = config.keepScreenOn,
                    onCheckedChange = { v -> onUpdateConfig { it.copy(keepScreenOn = v) } },
                )
            }
        }

        // 1.5. Upstream AALC Hot-Update (Layer 1 Assets + Layer 2 Data-Driven Rules)
        item {
            val isBusy = hotUpdateState is HotUpdateState.Checking ||
                hotUpdateState is HotUpdateState.Downloading ||
                hotUpdateState is HotUpdateState.Installing
            SectionCard(
                title = "资源与规则热更新（AALC 上游同步）",
                subtitle = "免重装 APK 更新模板图、ROI 锚点、卡包权重、商店/事件规则表与 ONNX 模型",
                icon = Icons.Rounded.CloudDownload,
            ) {
                val localCommit = localAssetInfo.upstreamCommit.take(8).ifBlank { "未知" }
                val localInfoText = buildString {
                    append("当前上游版本：$localCommit")
                    if (localAssetInfo.generatedAt.isNotBlank()) {
                        append("  ·  构建于 ${localAssetInfo.generatedAt.take(10)}")
                    }
                    if (localAssetInfo.hasPendingDaemonSync) {
                        append("\n待同步到 Shizuku 守护进程（连接 Shizuku 后自动生效）")
                    }
                }
                Text(
                    text = localInfoText,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                OutlinedTextField(
                    value = config.updateManifestUrl,
                    onValueChange = { url -> onUpdateConfig { it.copy(updateManifestUrl = url) } },
                    label = { Text("manifest.json 订阅地址（GitHub Release assets-latest）") },
                    placeholder = {
                        Text(
                            "https://github.com/OWNER/REPO/releases/download/assets-latest/manifest.json",
                            fontSize = 11.sp,
                        )
                    },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )

                Text("GitHub 下载加速前缀", style = MaterialTheme.typography.labelMedium)
                Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                    val presets = listOf(
                        "直连" to "",
                        "gh-proxy.org" to "https://gh-proxy.org/",
                        "ghfast.top" to "https://ghfast.top/",
                    )
                    presets.forEach { (label, prefix) ->
                        FilterChip(
                            selected = config.updateMirrorPrefix.trim() == prefix,
                            onClick = { onUpdateConfig { it.copy(updateMirrorPrefix = prefix) } },
                            label = { Text(label, maxLines = 1) },
                        )
                    }
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Button(
                        onClick = {
                            updaterScope.launch {
                                assetUpdater.checkForUpdate(
                                    manifestUrl = config.updateManifestUrl,
                                    mirrorPrefix = config.updateMirrorPrefix,
                                )
                            }
                        },
                        enabled = !isBusy && config.updateManifestUrl.isNotBlank(),
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(if (hotUpdateState is HotUpdateState.Checking) "检查中…" else "检查更新", maxLines = 1)
                    }

                    val availManifest = when (val st = hotUpdateState) {
                        is HotUpdateState.Available -> st.manifest
                        is HotUpdateState.UpToDate -> st.manifest
                        else -> null
                    }
                    if (availManifest != null) {
                        val needsFull = (hotUpdateState as? HotUpdateState.Available)?.needsFullBundle == true
                        val pkg = if (needsFull) availManifest.full else availManifest.lite
                        val sizeMb = String.format(java.util.Locale.US, "%.1f MB", pkg.size / (1024.0 * 1024.0))
                        OutlinedButton(
                            onClick = {
                                updaterScope.launch {
                                    assetUpdater.downloadAndInstall(
                                        manifest = availManifest,
                                        mirrorPrefix = config.updateMirrorPrefix,
                                        forceFull = needsFull,
                                        onUiAssetsUpdated = onReloadThemePacks,
                                        onPushToDaemon = onPushUpdateToDaemon,
                                    )
                                }
                            },
                            enabled = !isBusy,
                            modifier = Modifier.weight(1f),
                        ) {
                            Text(
                                if (hotUpdateState is HotUpdateState.UpToDate) "重下轻量包 ($sizeMb)" else "立即热更新 ($sizeMb)",
                                maxLines = 1,
                            )
                        }
                    }
                }

                when (val st = hotUpdateState) {
                    is HotUpdateState.Idle -> Unit
                    is HotUpdateState.Checking -> {
                        LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                    }
                    is HotUpdateState.UpToDate -> {
                        Text(
                            text = "已是最新（上游 ${st.manifest.upstreamCommit.take(8)}：${st.manifest.upstreamSubject.take(40)}）",
                            style = MaterialTheme.typography.bodySmall,
                            color = colors.success,
                        )
                    }
                    is HotUpdateState.Available -> {
                        val liteMb = String.format(java.util.Locale.US, "%.1f MB", st.manifest.lite.size / (1024.0 * 1024.0))
                        val fullMb = String.format(java.util.Locale.US, "%.1f MB", st.manifest.full.size / (1024.0 * 1024.0))
                        Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                            Text(
                                text = "发现新版本：上游 ${st.manifest.upstreamCommit.take(8)} — ${st.manifest.upstreamSubject.take(48)}",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.primary,
                            )
                            Text(
                                text = if (st.needsFullBundle) {
                                    "检测到模型变更，建议更新全量包（$fullMb）"
                                } else {
                                    "模型未变动，仅需更新轻量资源+规则包（$liteMb）"
                                },
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                    is HotUpdateState.Downloading -> {
                        val progress = if (st.totalBytes > 0L) {
                            (st.downloadedBytes.toFloat() / st.totalBytes.toFloat()).coerceIn(0f, 1f)
                        } else {
                            0f
                        }
                        if (st.totalBytes > 0L) {
                            LinearProgressIndicator(progress = { progress }, modifier = Modifier.fillMaxWidth())
                        } else {
                            LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                        }
                        Text(
                            text = "正在下载 ${st.packageLabel}… ${st.downloadedBytes / 1024} KB / ${st.totalBytes / 1024} KB",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    is HotUpdateState.Installing -> {
                        LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                        Text(
                            text = st.message,
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    is HotUpdateState.Success -> {
                        Text(
                            text = st.message,
                            style = MaterialTheme.typography.bodySmall,
                            color = colors.success,
                        )
                    }
                    is HotUpdateState.Error -> {
                        Text(
                            text = st.message,
                            style = MaterialTheme.typography.bodySmall,
                            color = colors.danger,
                        )
                    }
                }
            }
        }

        // 2. M2/M3 Vision & Model Diagnostics
        item {
            SectionCard(
                title = "M2/M3 端侧视觉与模型诊断",
                subtitle = "OpenCV 模板匹配、RapidOCR PP-OCRv4、YOLO 节点检测与手动触控注入",
                icon = Icons.Rounded.BugReport,
            ) {
                Button(
                    onClick = { client.scanAalcAnchors(config.resourceDir) },
                    enabled = state.connected,
                    modifier = Modifier.fillMaxWidth(),
                ) { Text("Scan AALC Anchors (OpenCV)", maxLines = 1) }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Button(
                        onClick = { client.runLiveOcr(config.resourceDir, label = "ocr") },
                        enabled = state.connected,
                        modifier = Modifier.weight(1f),
                    ) { Text("Run RapidOCR (ONNX)", maxLines = 2) }
                    OutlinedButton(
                        onClick = {
                            client.runLiveOcr(
                                resourceDir = config.resourceDir,
                                x = 0,
                                y = 0,
                                w = DaemonConstants.VIRTUAL_WIDTH,
                                h = DaemonConstants.VIRTUAL_HEIGHT / 2,
                                label = "ocr-roi",
                            )
                        },
                        enabled = state.connected,
                        modifier = Modifier.weight(1f),
                    ) { Text("RapidOCR Top-Half ROI", maxLines = 2) }
                }

                Button(
                    onClick = { client.benchmarkNodeDetector(config.resourceDir) },
                    enabled = state.connected,
                    modifier = Modifier.fillMaxWidth(),
                ) { Text("Bench MD Node ONNX (best.onnx)", maxLines = 1) }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Button(
                        onClick = { client.startDailyEnkephalin(dryRun = true, resourceDir = config.resourceDir) },
                        enabled = state.connected && !state.coreLoopRunning,
                        modifier = Modifier.weight(1f),
                    ) { Text("Daily: Enkephalin (Dry)", maxLines = 2) }
                    Button(
                        onClick = { client.startDailyEnkephalin(dryRun = false, resourceDir = config.resourceDir) },
                        enabled = state.connected && !state.coreLoopRunning,
                        modifier = Modifier.weight(1f),
                    ) { Text("Daily: Enkephalin (Live)", maxLines = 2) }
                }

                HorizontalDivider(color = colors.cardBorder)

                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    OutlinedTextField(
                        value = tapX,
                        onValueChange = { input -> tapX = input.filter(Char::isDigit).take(4) },
                        label = { Text("X") },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        modifier = Modifier.weight(1f),
                    )
                    OutlinedTextField(
                        value = tapY,
                        onValueChange = { input -> tapY = input.filter(Char::isDigit).take(4) },
                        label = { Text("Y") },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        modifier = Modifier.weight(1f),
                    )
                    Button(
                        onClick = {
                            val x = tapX.toIntOrNull() ?: return@Button
                            val y = tapY.toIntOrNull() ?: return@Button
                            client.injectTap(x, y)
                        },
                        enabled = state.connected && state.displayId >= 0,
                    ) { Text("Inject Tap") }
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    val keyEnabled = state.connected && state.displayId >= 0
                    OutlinedButton(
                        onClick = { client.injectKey(KeyEvent.KEYCODE_P, "P") },
                        enabled = keyEnabled,
                        modifier = Modifier.weight(1f),
                    ) { Text("Key: P") }
                    OutlinedButton(
                        onClick = { client.injectKey(KeyEvent.KEYCODE_ENTER, "Enter") },
                        enabled = keyEnabled,
                        modifier = Modifier.weight(1f),
                    ) { Text("Key: Enter") }
                    OutlinedButton(
                        onClick = { client.injectKey(KeyEvent.KEYCODE_ESCAPE, "Esc") },
                        enabled = keyEnabled,
                        modifier = Modifier.weight(1f),
                    ) { Text("Key: Esc") }
                }

                if (state.visionResult.isNotBlank()) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Text(
                            "结果 (${state.visionTag}) · ${state.visionResult.length} chars",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        Spacer(Modifier.weight(1f))
                        TextButton(
                            onClick = { clipboard.setText(AnnotatedString(state.visionResult)) },
                        ) { Text("复制 JSON") }
                    }
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(180.dp)
                            .clip(RoundedCornerShape(10.dp))
                            .background(colors.logBg)
                            .border(1.dp, colors.logBorder, RoundedCornerShape(10.dp))
                            .verticalScroll(resultScroll)
                            .padding(10.dp),
                    ) {
                        Text(
                            text = state.visionResult,
                            style = MaterialTheme.typography.bodySmall,
                            color = colors.logText,
                            fontFamily = FontFamily.Monospace,
                            fontSize = 10.sp,
                        )
                    }
                }
            }
        }

        // 3. Live Log Console
        item {
            SectionCard(
                title = "实时日志控制台",
                subtitle = "共 ${state.logs.size}/200 条（筛选后 ${filteredLogs.size} 条）",
                icon = Icons.Rounded.Terminal,
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    listOf("ALL", "I", "W", "E").forEach { level ->
                        FilterChip(
                            selected = logFilter == level,
                            onClick = { logFilter = level },
                            label = { Text(level) },
                        )
                    }
                    Spacer(Modifier.weight(1f))
                    TextButton(
                        onClick = {
                            val dump = filteredLogs.joinToString("\n") {
                                "${it.time} ${it.level}/${it.tag}: ${it.message}"
                            }
                            clipboard.setText(AnnotatedString(dump))
                        },
                        enabled = filteredLogs.isNotEmpty(),
                        contentPadding = PaddingValues(horizontal = 8.dp),
                    ) {
                        Icon(Icons.Rounded.ContentCopy, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text("复制")
                    }
                    TextButton(
                        onClick = client::clearLogs,
                        contentPadding = PaddingValues(horizontal = 8.dp),
                    ) {
                        Icon(Icons.Rounded.DeleteSweep, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(4.dp))
                        Text("清空")
                    }
                }

                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(220.dp)
                        .clip(RoundedCornerShape(10.dp))
                        .background(colors.logBg)
                        .border(1.dp, colors.logBorder, RoundedCornerShape(10.dp))
                        .verticalScroll(logScroll)
                        .padding(10.dp),
                ) {
                    if (filteredLogs.isEmpty()) {
                        Text(
                            "暂无日志",
                            style = MaterialTheme.typography.bodySmall,
                            color = colors.mutedText,
                        )
                    } else {
                        Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                            filteredLogs.forEach { LogLineRow(it) }
                        }
                    }
                }

                Text(
                    text = "持久化日志目录：${AppLogStore.logDirPath(context)}",
                    style = MaterialTheme.typography.labelSmall,
                    color = colors.mutedText,
                )
            }
        }

        // 4. Manual feedback: description + nearby persistent logs packaged into a zip
        item {
            SectionCard(
                title = "问题反馈与日志打包",
                subtitle = "自动收集点击前 ${FeedbackExporter.WINDOW_BEFORE_MS / 60_000} 分钟内的持久化日志，与问题描述、当前配置一起打包为 ZIP",
                icon = Icons.Rounded.BugReport,
            ) {
                OutlinedTextField(
                    value = feedbackDescription,
                    onValueChange = { feedbackDescription = it },
                    label = { Text("问题描述") },
                    placeholder = { Text("例如：镜牢第 3 层商店点击后卡住，可补充复现步骤…") },
                    minLines = 3,
                    maxLines = 6,
                    modifier = Modifier.fillMaxWidth(),
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Button(
                        onClick = {
                            if (feedbackBusy) return@Button
                            val descriptionSnapshot = feedbackDescription.trim()
                            val stateSnapshot = state
                            val configJsonSnapshot = runCatching { configToJson(config) }.getOrDefault("{}")
                            feedbackBusy = true
                            feedbackMessage = null
                            feedbackSuccess = false
                            feedbackScope.launch {
                                val result = runCatching {
                                    FeedbackExporter.create(
                                        context = context.applicationContext,
                                        description = descriptionSnapshot,
                                        state = stateSnapshot,
                                        configJson = configJsonSnapshot,
                                    )
                                }
                                feedbackBusy = false
                                result.onSuccess { artifact ->
                                    feedbackZip = artifact.zipFile
                                    feedbackSuccess = true
                                    val sizeKb = (artifact.zipFile.length() + 1023L) / 1024L
                                    val shared = FeedbackShare.share(context, artifact.zipFile)
                                    feedbackMessage = buildString {
                                        append("已生成：${artifact.zipFile.absolutePath}")
                                        append("（${artifact.logLineCount} 行日志，${sizeKb} KB）")
                                        append(if (shared) "，已打开分享面板" else "，请点击下方按钮手动分享")
                                    }
                                }.onFailure { err ->
                                    feedbackZip = null
                                    feedbackSuccess = false
                                    feedbackMessage = "生成失败：${err.message ?: err.javaClass.simpleName}"
                                }
                            }
                        },
                        enabled = !feedbackBusy,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(if (feedbackBusy) "正在打包…" else "生成并分享反馈包", maxLines = 1)
                    }
                    if (feedbackZip != null) {
                        OutlinedButton(
                            onClick = {
                                feedbackZip?.let { zip ->
                                    val shared = FeedbackShare.share(context, zip)
                                    feedbackMessage = if (shared) {
                                        "已打开分享面板：${zip.absolutePath}"
                                    } else {
                                        "无法打开分享面板，请手动获取文件：${zip.absolutePath}"
                                    }
                                    feedbackSuccess = shared
                                }
                            },
                            modifier = Modifier.weight(1f),
                        ) {
                            Text("再次分享 ZIP", maxLines = 1)
                        }
                    }
                }
                feedbackMessage?.let { message ->
                    Text(
                        text = message,
                        style = MaterialTheme.typography.bodySmall,
                        color = if (feedbackSuccess) colors.success else colors.danger,
                    )
                }
                Text(
                    text = "日志目录：${AppLogStore.logDirPath(context)}\n反馈 ZIP 会保存在应用外部目录 files/feedback 下，最多保留最近 20 份",
                    style = MaterialTheme.typography.labelSmall,
                    color = colors.mutedText,
                )
            }
        }

        item { Spacer(Modifier.height(12.dp)) }
    }
}

@Composable
private fun LogLineRow(entry: LogEntry) {
    val colors = AalcTheme.colors
    val color = when (entry.level) {
        "E" -> colors.logError
        "W" -> colors.logWarn
        "I" -> colors.logInfo
        else -> colors.logText
    }
    Text(
        text = "${entry.time}  ${entry.level}/${entry.tag}  ${entry.message}",
        style = MaterialTheme.typography.bodySmall,
        fontFamily = FontFamily.Monospace,
        fontSize = 11.sp,
        color = color,
    )
}
