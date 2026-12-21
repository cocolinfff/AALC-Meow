package io.github.aalc.android.app

import android.app.PendingIntent
import android.app.PictureInPictureParams
import android.app.RemoteAction
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.res.Configuration
import android.graphics.drawable.Icon as AndroidIcon
import android.os.Build
import android.os.Bundle
import android.util.Log
import android.util.Rational
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.SystemBarStyle
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.AutoAwesomeMotion
import androidx.compose.material.icons.rounded.CollectionsBookmark
import androidx.compose.material.icons.rounded.Groups
import androidx.compose.material.icons.rounded.Tune
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.NavigationBarItemDefaults
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import io.github.aalc.android.app.data.AssetUpdater
import io.github.aalc.android.app.data.BundledAssetsHelper
import io.github.aalc.android.app.data.ConfigRepository
import io.github.aalc.android.app.model.AalcConfig
import io.github.aalc.android.app.model.AalcTaskCatalog
import io.github.aalc.android.app.model.ThemePackEntry
import io.github.aalc.android.app.ui.components.LiveViewportPanel
import io.github.aalc.android.app.ui.screens.TasksScreen
import io.github.aalc.android.app.ui.screens.TeamsScreen
import io.github.aalc.android.app.ui.screens.ThemePacksScreen
import io.github.aalc.android.app.ui.screens.ToolsSettingsScreen
import io.github.aalc.android.app.ui.theme.AalcTheme

private enum class AalcTab(val label: String, val icon: ImageVector) {
    TASKS("挂机任务", Icons.Rounded.AutoAwesomeMotion),
    TEAMS("镜牢编队", Icons.Rounded.Groups),
    THEME_PACKS("主题包", Icons.Rounded.CollectionsBookmark),
    TOOLS("调试设置", Icons.Rounded.Tune),
}

/**
 * Main AALC-Meow mobile workspace:
 * - Top half: Unobstructed 16:9 Virtual Display preview + Tap-to-Intervene + slim bottom control bar + PiP
 * - Bottom half: 4-tab Material 3 configuration & diagnostics workspace
 * - In Picture-in-Picture mode: pure preview-only full-bleed 16:9 window
 */
class MainActivity : ComponentActivity() {

    companion object {
        private const val TAG = "AalcMainActivity"
        private const val ACTION_PIP_INTERRUPT = "io.github.aalc.android.PIP_INTERRUPT"
    }

    private val client by lazy { DaemonClient.get(this) }
    private val configRepo by lazy { ConfigRepository.get(this) }
    private val assetUpdater by lazy { AssetUpdater.get(this) }
    private var inPipMode by mutableStateOf(false)

    private val pipReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (intent?.action == ACTION_PIP_INTERRUPT) {
                client.interruptTask()
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        inPipMode = isInPictureInPictureMode
        ContextCompat.registerReceiver(
            this,
            pipReceiver,
            IntentFilter(ACTION_PIP_INTERRUPT),
            ContextCompat.RECEIVER_NOT_EXPORTED,
        )
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.auto(
                android.graphics.Color.TRANSPARENT,
                android.graphics.Color.TRANSPARENT,
            ),
            navigationBarStyle = SystemBarStyle.auto(
                android.graphics.Color.TRANSPARENT,
                android.graphics.Color.TRANSPARENT,
            ),
        )
        setContent {
            val state by client.state.collectAsState()
            val config by configRepo.config.collectAsState()
            val themePacks by configRepo.themePacks.collectAsState()
            val uiAssetsReady by BundledAssetsHelper.uiAssetsReady.collectAsState()

            LaunchedEffect(Unit) {
                if (BundledAssetsHelper.ensureUiAssetsExtracted(applicationContext)) {
                    configRepo.reloadThemePacks(configRepo.config.value.resourceDir)
                    assetUpdater.refreshLocalInfo()
                }
            }

            // Whenever Shizuku connects, flush any offline-downloaded hot-update zip into the daemon.
            LaunchedEffect(state.connected) {
                if (state.connected) {
                    assetUpdater.flushPendingDaemonUpdate { zipFile, sha, isLite ->
                        client.installAssetBundle(zipFile, sha, isLite, configRepo.config.value.resourceDir)
                    }
                }
            }

            // Pause live preview polling only on ON_STOP (so PiP mode, which is PAUSED+STARTED, keeps updating).
            val lifecycleOwner = LocalLifecycleOwner.current
            DisposableEffect(lifecycleOwner) {
                val observer = LifecycleEventObserver { _, event ->
                    when (event) {
                        Lifecycle.Event.ON_START -> client.onForegroundChanged(true)
                        Lifecycle.Event.ON_STOP -> client.onForegroundChanged(false)
                        else -> Unit
                    }
                }
                lifecycleOwner.lifecycle.addObserver(observer)
                onDispose { lifecycleOwner.lifecycle.removeObserver(observer) }
            }

            // Keep PiP RemoteAction ("中断任务") synced with coreLoopRunning.
            LaunchedEffect(state.coreLoopRunning) {
                runCatching { setPictureInPictureParams(buildPipParams(state.coreLoopRunning)) }
            }

            // Honor Keep Screen On setting AND always keep the screen awake while a task runs.
            LaunchedEffect(config.keepScreenOn, state.coreLoopRunning, inPipMode) {
                if (config.keepScreenOn || state.coreLoopRunning) {
                    window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                } else {
                    window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                }
            }

            AalcTheme {
                if (inPipMode) {
                    Box(
                        modifier = Modifier
                            .fillMaxSize()
                            .background(Color.Black),
                        contentAlignment = Alignment.Center,
                    ) {
                        val bitmap = state.preview
                        if (bitmap != null) {
                            Image(
                                bitmap = bitmap.asImageBitmap(),
                                contentDescription = "虚拟屏画中画预览",
                                modifier = Modifier.fillMaxSize(),
                                contentScale = ContentScale.Fit,
                            )
                        }
                    }
                } else {
                    AalcWorkspace(
                        state = state,
                        config = config,
                        themePacks = themePacks,
                        uiAssetsReady = uiAssetsReady,
                        client = client,
                        assetUpdater = assetUpdater,
                        configToJson = { configRepo.toConfigJson(it) },
                        onUpdateConfig = configRepo::update,
                        onReloadThemePacks = { configRepo.reloadThemePacks(config.resourceDir) },
                        onPushUpdateToDaemon = { zipFile, sha, isLite ->
                            client.installAssetBundle(zipFile, sha, isLite, config.resourceDir)
                        },
                        onEnterPip = ::enterPipMode,
                    )
                }
            }
        }
    }

    override fun onDestroy() {
        runCatching { unregisterReceiver(pipReceiver) }
        super.onDestroy()
    }

    override fun onPictureInPictureModeChanged(
        isInPictureInPictureMode: Boolean,
        newConfig: Configuration,
    ) {
        super.onPictureInPictureModeChanged(isInPictureInPictureMode, newConfig)
        inPipMode = isInPictureInPictureMode
    }

    private fun buildPipParams(coreLoopRunning: Boolean): PictureInPictureParams {
        val builder = PictureInPictureParams.Builder()
            .setAspectRatio(Rational(16, 9))
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            builder.setSeamlessResizeEnabled(true)
        }
        if (coreLoopRunning) {
            val intent = Intent(ACTION_PIP_INTERRUPT).setPackage(packageName)
            val pendingIntent = PendingIntent.getBroadcast(
                this,
                0,
                intent,
                PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
            )
            val stopAction = RemoteAction(
                AndroidIcon.createWithResource(this, android.R.drawable.ic_media_pause),
                "中断任务",
                "立即中断当前自动化任务",
                pendingIntent,
            )
            builder.setActions(listOf(stopAction))
        } else {
            builder.setActions(emptyList())
        }
        return builder.build()
    }

    private fun enterPipMode() {
        client.setLivePreviewEnabled(true)
        val params = buildPipParams(client.state.value.coreLoopRunning)
        runCatching {
            enterPictureInPictureMode(params)
        }.onFailure { err ->
            Log.w(TAG, "Failed to enter Picture-in-Picture mode", err)
        }
    }
}

@Composable
private fun AalcWorkspace(
    state: DebugUiState,
    config: AalcConfig,
    themePacks: List<ThemePackEntry>,
    uiAssetsReady: Boolean,
    client: DaemonClient,
    assetUpdater: AssetUpdater,
    configToJson: (AalcConfig) -> String,
    onUpdateConfig: ((AalcConfig) -> AalcConfig) -> Unit,
    onReloadThemePacks: () -> Unit,
    onPushUpdateToDaemon: suspend (java.io.File, String, Boolean) -> Boolean,
    onEnterPip: () -> Unit,
) {
    var currentTab by rememberSaveable { mutableStateOf(AalcTab.TASKS) }
    var previewExpanded by rememberSaveable { mutableStateOf(true) }
    val colors = AalcTheme.colors

    Scaffold(
        containerColor = MaterialTheme.colorScheme.background,
        bottomBar = {
            Column {
                HorizontalDivider(color = colors.cardBorder, thickness = 1.dp)
                NavigationBar(
                    containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
                    tonalElevation = 0.dp,
                ) {
                    val navItemColors = NavigationBarItemDefaults.colors(
                        selectedIconColor = MaterialTheme.colorScheme.onPrimaryContainer,
                        selectedTextColor = MaterialTheme.colorScheme.primary,
                        indicatorColor = MaterialTheme.colorScheme.primaryContainer,
                        unselectedIconColor = colors.mutedText,
                        unselectedTextColor = colors.mutedText,
                    )
                    AalcTab.entries.forEach { tab ->
                        val selected = currentTab == tab
                        NavigationBarItem(
                            selected = selected,
                            onClick = { currentTab = tab },
                            icon = { Icon(tab.icon, contentDescription = tab.label) },
                            label = {
                                Text(
                                    text = tab.label,
                                    fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Medium,
                                    maxLines = 1,
                                )
                            },
                            colors = navItemColors,
                        )
                    }
                }
            }
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) {
            LiveViewportPanel(
                state = state,
                config = config,
                client = client,
                expanded = previewExpanded,
                onToggleExpanded = { previewExpanded = !previewExpanded },
                onStartCheckedTasks = {
                    val batchId = AalcTaskCatalog.batchTaskId(config)
                    if (batchId != null) {
                        client.startTask(batchId, configToJson(config), config.resourceDir)
                    }
                },
                onEnterPip = onEnterPip,
                modifier = Modifier
                    .fillMaxWidth()
                    .statusBarsPadding(),
            )
            HorizontalDivider(color = colors.cardBorder, thickness = 1.dp)

            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f),
            ) {
                when (currentTab) {
                    AalcTab.TASKS -> TasksScreen(
                        state = state,
                        config = config,
                        client = client,
                        configToJson = configToJson,
                        onUpdateConfig = onUpdateConfig,
                    )
                    AalcTab.TEAMS -> TeamsScreen(
                        config = config,
                        onUpdateConfig = onUpdateConfig,
                        uiAssetsReady = uiAssetsReady,
                    )
                    AalcTab.THEME_PACKS -> ThemePacksScreen(
                        config = config,
                        themePacks = themePacks,
                        onUpdateConfig = onUpdateConfig,
                    )
                    AalcTab.TOOLS -> ToolsSettingsScreen(
                        state = state,
                        config = config,
                        client = client,
                        assetUpdater = assetUpdater,
                        onUpdateConfig = onUpdateConfig,
                        onReloadThemePacks = onReloadThemePacks,
                        onPushUpdateToDaemon = onPushUpdateToDaemon,
                        configToJson = configToJson,
                    )
                }
            }
        }
    }
}
