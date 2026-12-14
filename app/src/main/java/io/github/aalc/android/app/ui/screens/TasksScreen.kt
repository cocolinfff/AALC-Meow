package io.github.aalc.android.app.ui.screens

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.expandVertically
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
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
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.KeyboardArrowDown
import androidx.compose.material.icons.rounded.KeyboardArrowUp
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.PlaylistPlay
import androidx.compose.material.icons.rounded.Stop
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import io.github.aalc.android.app.DaemonClient
import io.github.aalc.android.app.DebugUiState
import io.github.aalc.android.app.model.AalcConfig
import io.github.aalc.android.app.model.AalcTaskCatalog
import io.github.aalc.android.app.ui.components.IntStepperRow
import io.github.aalc.android.app.ui.components.SettingSwitchRow
import io.github.aalc.android.app.ui.theme.AalcTheme

/**
 * MAA-Meow style Independent-Runnable Task List:
 * - Each of the 5 core tasks can be checked for batch execution, expanded inline for parameters,
 *   or launched independently via its own Play / Stop button.
 */
@Composable
fun TasksScreen(
    state: DebugUiState,
    config: AalcConfig,
    client: DaemonClient,
    configToJson: (AalcConfig) -> String,
    onUpdateConfig: ((AalcConfig) -> AalcConfig) -> Unit,
    modifier: Modifier = Modifier,
) {
    var expandedTaskId by rememberSaveable { mutableStateOf<String?>(null) }

    val colors = AalcTheme.colors
    val checkedIds = AalcTaskCatalog.checkedTaskIds(config)
    val batchId = AalcTaskCatalog.batchTaskId(config)
    val isBatchRunning = state.coreLoopRunning && state.activeTaskId?.startsWith("batch:") == true

    fun toggleExpand(taskId: String) {
        expandedTaskId = if (expandedTaskId == taskId) null else taskId
    }

    fun isTaskActive(taskId: String): Boolean {
        if (!state.coreLoopRunning) return false
        val active = state.activeTaskId ?: return false
        return active == taskId || active.removePrefix("batch:").split(',').contains(taskId)
    }

    fun runSingleTask(taskId: String) {
        client.startTask(taskId, configToJson(config), config.resourceDir)
    }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(12.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        // Batch execute header bar
        item {
            Button(
                onClick = {
                    if (isBatchRunning) {
                        client.interruptTask()
                    } else if (batchId != null) {
                        client.startTask(batchId, configToJson(config), config.resourceDir)
                    }
                },
                enabled = state.connected && (isBatchRunning || (!state.coreLoopRunning && batchId != null)),
                colors = if (isBatchRunning) {
                    ButtonDefaults.buttonColors(
                        containerColor = colors.danger,
                        contentColor = colors.onDanger,
                    )
                } else {
                    ButtonDefaults.buttonColors()
                },
                shape = RoundedCornerShape(14.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .height(46.dp),
            ) {
                Icon(
                    imageVector = if (isBatchRunning) Icons.Rounded.Stop else Icons.Rounded.PlaylistPlay,
                    contentDescription = null,
                    modifier = Modifier.size(20.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text(
                    text = when {
                        isBatchRunning -> "停止当前批量任务"
                        checkedIds.isEmpty() -> "一键执行已勾选任务 (未勾选)"
                        else -> "一键执行已勾选任务 (${checkedIds.size}项)"
                    },
                    fontWeight = FontWeight.SemiBold,
                )
            }
        }

        // 1. 体力换模块
        item(key = AalcTaskCatalog.TASK_ENKEPHALIN) {
            val enkSummary = buildString {
                append("全部转换")
                if (config.lunacyRefreshCount > 0) {
                    append(" · 狂气换体 ×${config.lunacyRefreshCount}")
                } else {
                    append(" · 狂气换体 ×0")
                }
            }
            IndependentTaskRow(
                taskId = AalcTaskCatalog.TASK_ENKEPHALIN,
                title = "体力换模块",
                summary = enkSummary,
                checked = !config.skipEnkephalin,
                expanded = expandedTaskId == AalcTaskCatalog.TASK_ENKEPHALIN,
                isRunningThis = isTaskActive(AalcTaskCatalog.TASK_ENKEPHALIN),
                canRun = state.connected && !state.coreLoopRunning,
                onCheckedChange = { checked -> onUpdateConfig { it.copy(skipEnkephalin = !checked) } },
                onToggleExpand = { toggleExpand(AalcTaskCatalog.TASK_ENKEPHALIN) },
                onRunOrStop = {
                    if (isTaskActive(AalcTaskCatalog.TASK_ENKEPHALIN)) client.interruptTask()
                    else runSingleTask(AalcTaskCatalog.TASK_ENKEPHALIN)
                },
            ) {
                IntStepperRow(
                    title = "狂气换体次数",
                    value = config.lunacyRefreshCount,
                    range = 0..3,
                    onValueChange = { v -> onUpdateConfig { it.copy(lunacyRefreshCount = v) } },
                )
            }
        }

        // 2. 经验采光本
        item(key = AalcTaskCatalog.TASK_EXP) {
            val expSummary = "${config.expCount}次 · 队伍#${config.dailyTeams}" +
                if (config.useContinuousCombat) " · 连战×${config.continuousCombatCount}" else ""
            IndependentTaskRow(
                taskId = AalcTaskCatalog.TASK_EXP,
                title = "经验采光本",
                summary = expSummary,
                checked = config.expEnabled,
                expanded = expandedTaskId == AalcTaskCatalog.TASK_EXP,
                isRunningThis = isTaskActive(AalcTaskCatalog.TASK_EXP),
                canRun = state.connected && !state.coreLoopRunning,
                onCheckedChange = { checked -> onUpdateConfig { it.copy(expEnabled = checked) } },
                onToggleExpand = { toggleExpand(AalcTaskCatalog.TASK_EXP) },
                onRunOrStop = {
                    if (isTaskActive(AalcTaskCatalog.TASK_EXP)) client.interruptTask()
                    else runSingleTask(AalcTaskCatalog.TASK_EXP)
                },
            ) {
                IntStepperRow(
                    title = "刷取次数 (set_EXP_count)",
                    value = config.expCount,
                    range = 0..20,
                    onValueChange = { v -> onUpdateConfig { it.copy(expCount = v) } },
                )
                IntStepperRow(
                    title = "日常队伍序号 (daily_teams)",
                    value = config.dailyTeams,
                    range = 1..40,
                    valueFormatter = { "#$it" },
                    onValueChange = { v -> onUpdateConfig { it.copy(dailyTeams = v) } },
                )
                SettingSwitchRow(
                    title = "连续作战 (use_continuous_combat)",
                    checked = config.useContinuousCombat,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(useContinuousCombat = checked) } },
                )
                if (config.useContinuousCombat) {
                    IntStepperRow(
                        title = "单次连战次数",
                        value = config.continuousCombatCount,
                        range = 1..20,
                        onValueChange = { v -> onUpdateConfig { it.copy(continuousCombatCount = v) } },
                    )
                }
            }
        }

        // 3. 纺锤采光本
        item(key = AalcTaskCatalog.TASK_THREAD) {
            val threadSummary = "${config.threadCount}次 · 队伍#${config.dailyTeams}"
            IndependentTaskRow(
                taskId = AalcTaskCatalog.TASK_THREAD,
                title = "纺锤采光本",
                summary = threadSummary,
                checked = config.threadEnabled,
                expanded = expandedTaskId == AalcTaskCatalog.TASK_THREAD,
                isRunningThis = isTaskActive(AalcTaskCatalog.TASK_THREAD),
                canRun = state.connected && !state.coreLoopRunning,
                onCheckedChange = { checked -> onUpdateConfig { it.copy(threadEnabled = checked) } },
                onToggleExpand = { toggleExpand(AalcTaskCatalog.TASK_THREAD) },
                onRunOrStop = {
                    if (isTaskActive(AalcTaskCatalog.TASK_THREAD)) client.interruptTask()
                    else runSingleTask(AalcTaskCatalog.TASK_THREAD)
                },
            ) {
                IntStepperRow(
                    title = "刷取次数 (set_thread_count)",
                    value = config.threadCount,
                    range = 0..20,
                    onValueChange = { v -> onUpdateConfig { it.copy(threadCount = v) } },
                )
                IntStepperRow(
                    title = "日常队伍序号 (daily_teams)",
                    value = config.dailyTeams,
                    range = 1..40,
                    valueFormatter = { "#$it" },
                    onValueChange = { v -> onUpdateConfig { it.copy(dailyTeams = v) } },
                )
            }
        }

        // 4. 领取奖励
        item(key = AalcTaskCatalog.TASK_REWARDS) {
            val rewardParts = buildList {
                if (config.claimMailReward) add("邮件")
                if (config.claimMissionReward) add("任务")
                if (config.claimPassReward) add("通行证")
            }
            val rewardSummary = if (rewardParts.isEmpty()) "未启用任何子项" else rewardParts.joinToString(" / ")
            IndependentTaskRow(
                taskId = AalcTaskCatalog.TASK_REWARDS,
                title = "领取奖励",
                summary = rewardSummary,
                checked = config.getReward,
                expanded = expandedTaskId == AalcTaskCatalog.TASK_REWARDS,
                isRunningThis = isTaskActive(AalcTaskCatalog.TASK_REWARDS),
                canRun = state.connected && !state.coreLoopRunning,
                onCheckedChange = { checked -> onUpdateConfig { it.copy(getReward = checked) } },
                onToggleExpand = { toggleExpand(AalcTaskCatalog.TASK_REWARDS) },
                onRunOrStop = {
                    if (isTaskActive(AalcTaskCatalog.TASK_REWARDS)) client.interruptTask()
                    else runSingleTask(AalcTaskCatalog.TASK_REWARDS)
                },
            ) {
                SettingSwitchRow(
                    title = "邮件奖励",
                    checked = config.claimMailReward,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(claimMailReward = checked) } },
                )
                SettingSwitchRow(
                    title = "任务奖励",
                    checked = config.claimMissionReward,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(claimMissionReward = checked) } },
                )
                SettingSwitchRow(
                    title = "通行证奖励",
                    checked = config.claimPassReward,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(claimPassReward = checked) } },
                )
            }
        }

        // 5. 自动镜牢
        item(key = AalcTaskCatalog.TASK_MIRROR) {
            val enabledTeamCount = config.teamsActiveQueue.count { it.enabled }
            val modeLabel = if (config.hardMirror) "困难" else "普通"
            val mirrorSummary = "$modeLabel · ${config.mirrorCount}次 · 队列${enabledTeamCount}队"
            IndependentTaskRow(
                taskId = AalcTaskCatalog.TASK_MIRROR,
                title = "自动镜牢",
                summary = mirrorSummary,
                checked = config.mirror,
                expanded = expandedTaskId == AalcTaskCatalog.TASK_MIRROR,
                isRunningThis = isTaskActive(AalcTaskCatalog.TASK_MIRROR),
                canRun = state.connected && !state.coreLoopRunning,
                onCheckedChange = { checked -> onUpdateConfig { it.copy(mirror = checked) } },
                onToggleExpand = { toggleExpand(AalcTaskCatalog.TASK_MIRROR) },
                onRunOrStop = {
                    if (isTaskActive(AalcTaskCatalog.TASK_MIRROR)) client.interruptTask()
                    else runSingleTask(AalcTaskCatalog.TASK_MIRROR)
                },
            ) {
                IntStepperRow(
                    title = "镜牢次数 (set_mirror_count)",
                    value = config.mirrorCount,
                    range = 1..99,
                    onValueChange = { v -> onUpdateConfig { it.copy(mirrorCount = v) } },
                )
                SettingSwitchRow(
                    title = "困难模式 (hard_mirror)",
                    checked = config.hardMirror,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(hardMirror = checked) } },
                )
                SettingSwitchRow(
                    title = "只打三层 (floor_3_exit)",
                    checked = config.floor3Exit,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(floor3Exit = checked) } },
                )
                SettingSwitchRow(
                    title = "无限刷牢 (infinite_dungeons)",
                    checked = config.infiniteDungeons,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(infiniteDungeons = checked) } },
                )
                SettingSwitchRow(
                    title = "不使用每周加成 (no_weekly_bonuses)",
                    checked = config.noWeeklyBonuses,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(noWeeklyBonuses = checked) } },
                )
                SettingSwitchRow(
                    title = "困难单次加成 (hard_mirror_single_bonuses)",
                    checked = config.hardMirrorSingleBonuses,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(hardMirrorSingleBonuses = checked) } },
                )
                SettingSwitchRow(
                    title = "保存奖励不领 (save_rewards)",
                    checked = config.saveRewards,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(saveRewards = checked) } },
                )

                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    Text(
                        text = "第 5 层活动卡包",
                        style = MaterialTheme.typography.bodyMedium,
                        fontWeight = FontWeight.Medium,
                    )
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        FilterChip(
                            selected = config.floor5EventPackMode == "select",
                            onClick = { onUpdateConfig { it.copy(floor5EventPackMode = "select") } },
                            label = { Text("选择活动卡包") },
                        )
                        FilterChip(
                            selected = config.floor5EventPackMode == "skip",
                            onClick = { onUpdateConfig { it.copy(floor5EventPackMode = "skip") } },
                            label = { Text("跳过活动卡包") },
                        )
                    }
                }

                SettingSwitchRow(
                    title = "战斗至全灭 (fight_to_last_man)",
                    checked = config.fightToLastMan,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(fightToLastMan = checked) } },
                )
                SettingSwitchRow(
                    title = "不跳过白棉花 (not_skip_whitegossypium)",
                    checked = config.notSkipWhiteGossypium,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(notSkipWhiteGossypium = checked) } },
                )
                SettingSwitchRow(
                    title = "键盘寻路 (mirror_keyboard_navigation)",
                    checked = config.mirrorKeyboardNavigation,
                    onCheckedChange = { checked -> onUpdateConfig { it.copy(mirrorKeyboardNavigation = checked) } },
                )
                SettingSwitchRow(
                    title = "简单寻路 (mirror_keyboard_simple_pathfinding)",
                    checked = config.mirrorKeyboardSimplePathfinding,
                    onCheckedChange = { checked ->
                        onUpdateConfig { it.copy(mirrorKeyboardSimplePathfinding = checked) }
                    },
                )
            }
        }

        item { Spacer(Modifier.height(8.dp)) }
    }
}

@Composable
private fun IndependentTaskRow(
    taskId: String,
    title: String,
    summary: String,
    checked: Boolean,
    expanded: Boolean,
    isRunningThis: Boolean,
    canRun: Boolean,
    onCheckedChange: (Boolean) -> Unit,
    onToggleExpand: () -> Unit,
    onRunOrStop: () -> Unit,
    expandedContent: @Composable ColumnScope.() -> Unit,
) {
    val colors = AalcTheme.colors
    val border = if (isRunningThis) {
        BorderStroke(1.5.dp, colors.success)
    } else {
        BorderStroke(1.dp, colors.cardBorder)
    }
    val containerColor = if (isRunningThis) {
        colors.successContainer.copy(alpha = if (colors.isDark) 0.32f else 0.55f)
    } else {
        MaterialTheme.colorScheme.surface
    }

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(16.dp),
        color = containerColor,
        border = border,
        tonalElevation = if (colors.isDark) 0.dp else 1.dp,
        shadowElevation = if (colors.isDark) 0.dp else 1.dp,
    ) {
        Column(modifier = Modifier.fillMaxWidth()) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .clickable(onClick = onToggleExpand)
                    .padding(start = 6.dp, end = 12.dp, top = 8.dp, bottom = 8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Checkbox(
                    checked = checked,
                    onCheckedChange = onCheckedChange,
                )
                Column(
                    modifier = Modifier
                        .weight(1f)
                        .padding(horizontal = 4.dp),
                ) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Text(
                            text = title,
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Icon(
                            imageVector = if (expanded) Icons.Rounded.KeyboardArrowUp else Icons.Rounded.KeyboardArrowDown,
                            contentDescription = if (expanded) "收起参数" else "展开参数",
                            tint = colors.mutedText,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                    Text(
                        text = if (isRunningThis) "运行中 · $summary" else summary,
                        style = MaterialTheme.typography.bodySmall,
                        color = if (isRunningThis) colors.success else colors.mutedText,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                Spacer(Modifier.width(6.dp))
                FilledTonalIconButton(
                    onClick = onRunOrStop,
                    enabled = isRunningThis || canRun,
                    colors = if (isRunningThis) {
                        IconButtonDefaults.filledTonalIconButtonColors(
                            containerColor = colors.danger,
                            contentColor = colors.onDanger,
                        )
                    } else {
                        IconButtonDefaults.filledTonalIconButtonColors(
                            containerColor = if (canRun) MaterialTheme.colorScheme.primaryContainer else colors.chipBg,
                            contentColor = if (canRun) MaterialTheme.colorScheme.onPrimaryContainer else colors.mutedText,
                        )
                    },
                    modifier = Modifier.size(38.dp),
                ) {
                    Icon(
                        imageVector = if (isRunningThis) Icons.Rounded.Stop else Icons.Rounded.PlayArrow,
                        contentDescription = if (isRunningThis) "停止 $taskId" else "单独运行 $taskId",
                        modifier = Modifier.size(20.dp),
                    )
                }
            }

            AnimatedVisibility(
                visible = expanded,
                enter = expandVertically(),
                exit = shrinkVertically(),
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(start = 14.dp, end = 14.dp, bottom = 12.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    HorizontalDivider(color = colors.cardBorder)
                    expandedContent()
                }
            }
        }
    }
}
