package io.github.aalc.android.app.ui.components

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.tween
import androidx.compose.animation.expandVertically
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.KeyboardArrowDown
import androidx.compose.material.icons.rounded.KeyboardArrowUp
import androidx.compose.material.icons.rounded.Link
import androidx.compose.material.icons.rounded.PictureInPictureAlt
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.RocketLaunch
import androidx.compose.material.icons.rounded.StopCircle
import androidx.compose.material.icons.rounded.Tv
import androidx.compose.material.icons.rounded.Videocam
import androidx.compose.material.icons.rounded.VideocamOff
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import io.github.aalc.android.app.DaemonClient
import io.github.aalc.android.app.DebugUiState
import io.github.aalc.android.app.model.AalcConfig
import io.github.aalc.android.app.model.AalcTaskCatalog
import io.github.aalc.android.app.ui.theme.AalcTheme

private data class TapRipple(
    val id: Long,
    val viewOffset: Offset,
)

/**
 * Unobstructed 16:9 Live Virtual Display viewport:
 * - Zero permanent overlays on the 16:9 preview canvas (only pure game frame + transient tap ripple)
 * - Direct Tap-to-Intervene across 100% of the screen
 * - Single slim 42dp control bar below the canvas (status pill + primary action + PiP/live/collapse)
 * - Sleek 38dp restore strip when collapsed
 */
@Composable
fun LiveViewportPanel(
    state: DebugUiState,
    config: AalcConfig,
    client: DaemonClient,
    expanded: Boolean,
    onToggleExpanded: () -> Unit,
    onStartCheckedTasks: () -> Unit,
    onEnterPip: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val colors = AalcTheme.colors
    var activeRipple by remember { mutableStateOf<TapRipple?>(null) }
    val rippleProgress = remember { Animatable(0f) }

    LaunchedEffect(activeRipple?.id) {
        if (activeRipple != null) {
            rippleProgress.snapTo(0f)
            rippleProgress.animateTo(1f, animationSpec = tween(durationMillis = 480))
            activeRipple = null
        }
    }

    val dotColor = when {
        state.connected -> colors.success
        state.connecting -> colors.warning
        else -> colors.offlineDot
    }
    val shortState = when {
        !state.connected -> if (state.connecting) "连接中" else "未连接"
        state.displayId < 0 -> "无虚拟屏"
        state.coreLoopRunning -> {
            val fsm = state.fsmState.ifBlank { "RUN" }
            "#${state.displayId} · $fsm"
        }
        else -> {
            val fsm = state.fsmState.ifBlank { "IDLE" }
            "#${state.displayId} · $fsm"
        }
    }

    Surface(
        modifier = modifier.fillMaxWidth(),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = 10.dp, end = 10.dp, top = 6.dp, bottom = 8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            if (!expanded) {
                // Sleek 1-line 38dp restore strip when preview is collapsed
                Surface(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(38.dp)
                        .clip(RoundedCornerShape(10.dp))
                        .clickable(onClick = onToggleExpanded),
                    shape = RoundedCornerShape(10.dp),
                    color = colors.chipBg,
                    border = BorderStroke(
                        width = 1.dp,
                        color = if (state.coreLoopRunning) colors.success.copy(alpha = 0.7f) else colors.cardBorder,
                    ),
                ) {
                    Row(
                        modifier = Modifier
                            .fillMaxSize()
                            .padding(start = 10.dp, end = 5.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Row(
                            modifier = Modifier.weight(1f),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(7.dp)
                                    .clip(CircleShape)
                                    .background(dotColor),
                            )
                            Text(
                                text = shortState,
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = if (state.coreLoopRunning) colors.success else MaterialTheme.colorScheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = "· 展开预览",
                                style = MaterialTheme.typography.labelSmall,
                                color = colors.mutedText,
                                maxLines = 1,
                            )
                        }
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            if (state.coreLoopRunning) {
                                Button(
                                    onClick = client::interruptTask,
                                    colors = ButtonDefaults.buttonColors(
                                        containerColor = colors.danger,
                                        contentColor = colors.onDanger,
                                    ),
                                    shape = RoundedCornerShape(8.dp),
                                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 0.dp),
                                    modifier = Modifier.height(28.dp),
                                ) {
                                    Text("中断", fontSize = 11.sp, fontWeight = FontWeight.Bold)
                                }
                            }
                            FilledTonalIconButton(
                                onClick = onEnterPip,
                                colors = IconButtonDefaults.filledTonalIconButtonColors(
                                    containerColor = MaterialTheme.colorScheme.surface,
                                    contentColor = MaterialTheme.colorScheme.onSurface,
                                ),
                                modifier = Modifier.size(28.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Rounded.PictureInPictureAlt,
                                    contentDescription = "画中画小窗",
                                    modifier = Modifier.size(15.dp),
                                )
                            }
                            FilledTonalIconButton(
                                onClick = onToggleExpanded,
                                colors = IconButtonDefaults.filledTonalIconButtonColors(
                                    containerColor = MaterialTheme.colorScheme.surface,
                                    contentColor = MaterialTheme.colorScheme.onSurface,
                                ),
                                modifier = Modifier.size(28.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Rounded.KeyboardArrowDown,
                                    contentDescription = "展开预览",
                                    modifier = Modifier.size(18.dp),
                                )
                            }
                        }
                    }
                }
            }

            // 1. 100% Unobstructed 16:9 Live Virtual Display Preview (ZERO permanent overlays)
            AnimatedVisibility(
                visible = expanded,
                enter = expandVertically(),
                exit = shrinkVertically(),
            ) {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .aspectRatio(16f / 9f)
                            .clip(RoundedCornerShape(12.dp))
                            .background(Color(0xFF090A0D))
                            .border(
                                width = if (state.coreLoopRunning) 1.5.dp else 1.dp,
                                color = if (state.coreLoopRunning) colors.success else colors.cardBorder,
                                shape = RoundedCornerShape(12.dp),
                            )
                            .pointerInput(state.connected, state.displayId, state.displayWidth, state.displayHeight) {
                                val boxSize = size
                                detectTapGestures { offset ->
                                    if (state.connected && state.displayId >= 0 && boxSize.width > 0 && boxSize.height > 0) {
                                        val mappedX = (offset.x / boxSize.width * state.displayWidth)
                                            .toInt()
                                            .coerceIn(0, state.displayWidth - 1)
                                        val mappedY = (offset.y / boxSize.height * state.displayHeight)
                                            .toInt()
                                            .coerceIn(0, state.displayHeight - 1)
                                        activeRipple = TapRipple(
                                            id = System.nanoTime(),
                                            viewOffset = offset,
                                        )
                                        client.injectTap(mappedX, mappedY)
                                    }
                                }
                            },
                        contentAlignment = Alignment.Center,
                    ) {
                        val bitmap = state.preview
                        if (bitmap != null) {
                            Image(
                                bitmap = bitmap.asImageBitmap(),
                                contentDescription = "虚拟屏实时画面",
                                modifier = Modifier.fillMaxSize(),
                                contentScale = ContentScale.Fit,
                            )
                        } else {
                            // Subtle placeholder inside the always-dark 16:9 game canvas
                            Column(
                                horizontalAlignment = Alignment.CenterHorizontally,
                                verticalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Rounded.Tv,
                                    contentDescription = null,
                                    tint = Color(0xFF6B7280),
                                    modifier = Modifier.size(26.dp),
                                )
                                Text(
                                    text = when {
                                        !state.connected -> "连接 Shizuku 后实时预览虚拟屏"
                                        state.displayId < 0 -> "未创建虚拟屏 (${config.displayWidth}×${config.displayHeight})"
                                        else -> "等待首帧画面…"
                                    },
                                    style = MaterialTheme.typography.bodySmall,
                                    color = Color(0xFF9EA6B8),
                                )
                            }
                        }

                        // Transient non-intercepting tap ripple dot only
                        val ripple = activeRipple
                        if (ripple != null) {
                            val p = rippleProgress.value
                            val radiusPx = 12f + 36f * p
                            val alpha = (1f - p).coerceIn(0f, 1f)
                            Canvas(modifier = Modifier.fillMaxSize()) {
                                drawCircle(
                                    color = colors.tapRipple.copy(alpha = alpha * 0.35f),
                                    radius = radiusPx,
                                    center = ripple.viewOffset,
                                )
                                drawCircle(
                                    color = colors.tapRipple.copy(alpha = alpha),
                                    radius = radiusPx,
                                    center = ripple.viewOffset,
                                    style = Stroke(width = 3f),
                                )
                            }
                        }
                    }

                    // 2. Single slim 42dp control bar BELOW the 16:9 canvas
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(42.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        // Left: compact status pill
                        StatusChip(
                            label = shortState,
                            containerColor = if (state.coreLoopRunning) {
                                colors.successContainer
                            } else {
                                colors.chipBg
                            },
                            contentColor = if (state.coreLoopRunning) {
                                colors.onSuccessContainer
                            } else {
                                colors.mutedText
                            },
                            borderColor = if (state.coreLoopRunning) {
                                colors.success.copy(alpha = 0.65f)
                            } else {
                                colors.cardBorder
                            },
                            dotColor = dotColor,
                            modifier = Modifier.widthIn(min = 68.dp, max = 110.dp),
                        )

                        // Center: primary contextual action
                        when {
                            state.coreLoopRunning -> {
                                val activeName = AalcTaskCatalog.displayName(state.activeTaskId)
                                Button(
                                    onClick = client::interruptTask,
                                    colors = ButtonDefaults.buttonColors(
                                        containerColor = colors.danger,
                                        contentColor = colors.onDanger,
                                    ),
                                    shape = RoundedCornerShape(10.dp),
                                    contentPadding = PaddingValues(horizontal = 10.dp),
                                    modifier = Modifier
                                        .weight(1f)
                                        .height(38.dp),
                                ) {
                                    Icon(Icons.Rounded.StopCircle, contentDescription = null, modifier = Modifier.size(16.dp))
                                    Spacer(Modifier.width(4.dp))
                                    Text(
                                        text = "立即中断 · $activeName",
                                        fontSize = 12.sp,
                                        fontWeight = FontWeight.Bold,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }
                            !state.connected -> {
                                Button(
                                    onClick = client::connectShizuku,
                                    enabled = !state.connecting,
                                    shape = RoundedCornerShape(10.dp),
                                    contentPadding = PaddingValues(horizontal = 10.dp),
                                    modifier = Modifier
                                        .weight(1f)
                                        .height(38.dp),
                                ) {
                                    Icon(Icons.Rounded.Link, contentDescription = null, modifier = Modifier.size(16.dp))
                                    Spacer(Modifier.width(4.dp))
                                    Text(
                                        text = if (state.connecting) "连接中…" else "连接 Shizuku",
                                        fontSize = 12.sp,
                                        fontWeight = FontWeight.SemiBold,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }
                            state.displayId < 0 -> {
                                Button(
                                    onClick = {
                                        client.initDisplayAndLaunchGame(
                                            packageName = config.gamePackage,
                                            width = config.displayWidth,
                                            height = config.displayHeight,
                                            dpi = config.displayDpi,
                                        )
                                    },
                                    shape = RoundedCornerShape(10.dp),
                                    contentPadding = PaddingValues(horizontal = 10.dp),
                                    modifier = Modifier
                                        .weight(1f)
                                        .height(38.dp),
                                ) {
                                    Icon(Icons.Rounded.RocketLaunch, contentDescription = null, modifier = Modifier.size(16.dp))
                                    Spacer(Modifier.width(4.dp))
                                    Text(
                                        text = "建屏并启动游戏",
                                        fontSize = 12.sp,
                                        fontWeight = FontWeight.SemiBold,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }
                            else -> {
                                val checkedCount = AalcTaskCatalog.checkedTaskIds(config).size
                                if (checkedCount > 0) {
                                    Button(
                                        onClick = onStartCheckedTasks,
                                        shape = RoundedCornerShape(10.dp),
                                        contentPadding = PaddingValues(horizontal = 10.dp),
                                        modifier = Modifier
                                            .weight(1f)
                                            .height(38.dp),
                                    ) {
                                        Icon(Icons.Rounded.PlayArrow, contentDescription = null, modifier = Modifier.size(18.dp))
                                        Spacer(Modifier.width(3.dp))
                                        Text(
                                            text = "启动勾选 ($checkedCount)",
                                            fontSize = 12.sp,
                                            fontWeight = FontWeight.SemiBold,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    }
                                } else {
                                    Button(
                                        onClick = { client.launchGame(config.gamePackage) },
                                        shape = RoundedCornerShape(10.dp),
                                        contentPadding = PaddingValues(horizontal = 10.dp),
                                        modifier = Modifier
                                            .weight(1f)
                                            .height(38.dp),
                                    ) {
                                        Icon(Icons.Rounded.RocketLaunch, contentDescription = null, modifier = Modifier.size(16.dp))
                                        Spacer(Modifier.width(4.dp))
                                        Text(
                                            text = "拉起游戏",
                                            fontSize = 12.sp,
                                            fontWeight = FontWeight.SemiBold,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                        )
                                    }
                                }
                            }
                        }

                        // Right: compact icon buttons (PiP, Live Preview toggle, Collapse)
                        FilledTonalIconButton(
                            onClick = onEnterPip,
                            colors = IconButtonDefaults.filledTonalIconButtonColors(
                                containerColor = colors.chipBg,
                                contentColor = MaterialTheme.colorScheme.onSurface,
                            ),
                            modifier = Modifier.size(34.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Rounded.PictureInPictureAlt,
                                contentDescription = "画中画小窗",
                                modifier = Modifier.size(17.dp),
                            )
                        }

                        val liveActive = state.livePreviewEnabled && state.connected && state.displayId >= 0
                        FilledTonalIconButton(
                            onClick = { client.setLivePreviewEnabled(!state.livePreviewEnabled) },
                            enabled = state.connected && state.displayId >= 0,
                            colors = IconButtonDefaults.filledTonalIconButtonColors(
                                containerColor = if (liveActive) MaterialTheme.colorScheme.primaryContainer else colors.chipBg,
                                contentColor = if (liveActive) MaterialTheme.colorScheme.onPrimaryContainer else MaterialTheme.colorScheme.onSurface,
                            ),
                            modifier = Modifier.size(34.dp),
                        ) {
                            Icon(
                                imageVector = if (state.livePreviewEnabled) Icons.Rounded.Videocam else Icons.Rounded.VideocamOff,
                                contentDescription = "切换实时预览",
                                modifier = Modifier.size(17.dp),
                            )
                        }

                        FilledTonalIconButton(
                            onClick = onToggleExpanded,
                            colors = IconButtonDefaults.filledTonalIconButtonColors(
                                containerColor = colors.chipBg,
                                contentColor = MaterialTheme.colorScheme.onSurface,
                            ),
                            modifier = Modifier.size(34.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Rounded.KeyboardArrowUp,
                                contentDescription = "折叠预览",
                                modifier = Modifier.size(20.dp),
                            )
                        }
                    }
                }
            }
        }
    }
}
