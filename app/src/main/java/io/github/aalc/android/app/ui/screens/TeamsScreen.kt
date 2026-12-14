package io.github.aalc.android.app.ui.screens

import android.graphics.BitmapFactory
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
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
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.Add
import androidx.compose.material.icons.rounded.ArrowDownward
import androidx.compose.material.icons.rounded.ArrowUpward
import androidx.compose.material.icons.rounded.DeleteOutline
import androidx.compose.material.icons.rounded.Edit
import androidx.compose.material.icons.rounded.Groups
import androidx.compose.material3.Button
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ModalBottomSheet
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.rememberModalBottomSheetState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ColorFilter
import androidx.compose.ui.graphics.ColorMatrix
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import io.github.aalc.android.app.model.AalcCatalog
import io.github.aalc.android.app.model.AalcConfig
import io.github.aalc.android.app.model.TeamConfig
import io.github.aalc.android.app.ui.components.IntStepperRow
import io.github.aalc.android.app.ui.components.SectionCard
import io.github.aalc.android.app.ui.components.SettingSwitchRow
import io.github.aalc.android.app.ui.components.StatusChip
import io.github.aalc.android.app.ui.theme.AalcTheme
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File
import java.util.Locale
import java.util.concurrent.ConcurrentHashMap

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun TeamsScreen(
    config: AalcConfig,
    onUpdateConfig: ((AalcConfig) -> AalcConfig) -> Unit,
    uiAssetsReady: Boolean = false,
    modifier: Modifier = Modifier,
) {
    var editingTeamId by remember { mutableStateOf<String?>(null) }
    val teams = config.teamsActiveQueue
    val portraits = rememberSinnerPortraits(config.resourceDir, uiAssetsReady)

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(12.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        item {
            SectionCard(
                title = "镜牢执行编队队列",
                subtitle = "支持多编队按序执行；点击编队卡片可配置 12 罪人、星光加成、商店与战斗策略。",
                icon = Icons.Rounded.Groups,
                trailing = {
                    Button(
                        onClick = {
                            val nextNumber = (teams.maxOfOrNull { it.teamNumber } ?: 0).coerceAtMost(39) + 1
                            val newTeam = TeamConfig.defaultTeam(nextNumber)
                            onUpdateConfig { it.copy(teamsActiveQueue = it.teamsActiveQueue + newTeam) }
                            editingTeamId = newTeam.id
                        },
                        contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                    ) {
                        Icon(Icons.Rounded.Add, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(4.dp))
                        Text("添加编队")
                    }
                },
            ) {
                Text(
                    text = "当前队列共 ${teams.size} 支编队（已启用 ${teams.count { it.enabled }} 支）",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }

        itemsIndexed(teams, key = { _, team -> team.id }) { index, team ->
            TeamQueueCard(
                team = team,
                portraits = portraits,
                canMoveUp = index > 0,
                canMoveDown = index < teams.lastIndex,
                canDelete = teams.size > 1,
                onToggleEnabled = { enabled ->
                    onUpdateConfig { cfg ->
                        cfg.copy(
                            teamsActiveQueue = cfg.teamsActiveQueue.map {
                                if (it.id == team.id) it.copy(enabled = enabled) else it
                            },
                        )
                    }
                },
                onMoveUp = {
                    if (index > 0) {
                        onUpdateConfig { cfg ->
                            val mutable = cfg.teamsActiveQueue.toMutableList()
                            val moved = mutable.removeAt(index)
                            mutable.add(index - 1, moved)
                            cfg.copy(teamsActiveQueue = mutable)
                        }
                    }
                },
                onMoveDown = {
                    if (index < teams.lastIndex) {
                        onUpdateConfig { cfg ->
                            val mutable = cfg.teamsActiveQueue.toMutableList()
                            val moved = mutable.removeAt(index)
                            mutable.add(index + 1, moved)
                            cfg.copy(teamsActiveQueue = mutable)
                        }
                    }
                },
                onDelete = {
                    if (teams.size > 1) {
                        onUpdateConfig { cfg ->
                            cfg.copy(teamsActiveQueue = cfg.teamsActiveQueue.filterNot { it.id == team.id })
                        }
                    }
                },
                onEdit = { editingTeamId = team.id },
            )
        }

        item { Spacer(Modifier.height(12.dp)) }
    }

    val targetTeam = teams.firstOrNull { it.id == editingTeamId }
    if (targetTeam != null) {
        val sheetState = rememberModalBottomSheetState(skipPartiallyExpanded = true)
        ModalBottomSheet(
            onDismissRequest = { editingTeamId = null },
            sheetState = sheetState,
            containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
        ) {
            TeamDetailEditor(
                team = targetTeam,
                portraits = portraits,
                onChange = { updated ->
                    onUpdateConfig { cfg ->
                        cfg.copy(
                            teamsActiveQueue = cfg.teamsActiveQueue.map {
                                if (it.id == updated.id) updated else it
                            },
                        )
                    }
                },
                onClose = { editingTeamId = null },
            )
        }
    }
}

@Composable
private fun TeamQueueCard(
    team: TeamConfig,
    portraits: Map<Int, ImageBitmap>,
    canMoveUp: Boolean,
    canMoveDown: Boolean,
    canDelete: Boolean,
    onToggleEnabled: (Boolean) -> Unit,
    onMoveUp: () -> Unit,
    onMoveDown: () -> Unit,
    onDelete: () -> Unit,
    onEdit: () -> Unit,
) {
    val colors = AalcTheme.colors
    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(16.dp))
            .clickable(onClick = onEdit),
        shape = RoundedCornerShape(16.dp),
        color = MaterialTheme.colorScheme.surface,
        border = BorderStroke(
            width = 1.dp,
            color = if (team.enabled) MaterialTheme.colorScheme.primary.copy(alpha = 0.45f) else colors.cardBorder,
        ),
        tonalElevation = if (colors.isDark) 0.dp else 1.dp,
        shadowElevation = if (colors.isDark) 0.dp else 1.dp,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 14.dp, vertical = 12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                StatusChip(
                    label = "#${team.teamNumber}",
                    containerColor = MaterialTheme.colorScheme.primaryContainer,
                    contentColor = MaterialTheme.colorScheme.onPrimaryContainer,
                )
                StatusChip(
                    label = team.archetype,
                    containerColor = MaterialTheme.colorScheme.secondaryContainer,
                    contentColor = MaterialTheme.colorScheme.onSecondaryContainer,
                )
                Text(
                    text = team.remark.ifBlank { "未命名编队" },
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                Switch(
                    checked = team.enabled,
                    onCheckedChange = onToggleEnabled,
                )
            }

            if (team.sinnersOrder.isEmpty()) {
                Text(
                    text = "未选择出战罪人",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            } else {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    team.sinnersOrder.forEachIndexed { idx, sinnerId ->
                        val sinnerName = AalcCatalog.SINNERS.firstOrNull { it.first == sinnerId }?.second ?: "#$sinnerId"
                        MiniSinnerBadge(
                            sinnerId = sinnerId,
                            orderNumber = idx + 1,
                            name = sinnerName,
                            portrait = portraits[sinnerId],
                        )
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = "技能替换: ${if (team.skillReplaceEnabled) team.skillReplaceMode else "关"} · 观测饰品: ${if (team.observeEgoGift) "开" else "关"}",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.weight(1f),
                )
                IconButton(onClick = onMoveUp, enabled = canMoveUp, modifier = Modifier.size(32.dp)) {
                    Icon(Icons.Rounded.ArrowUpward, contentDescription = "上移", modifier = Modifier.size(16.dp))
                }
                IconButton(onClick = onMoveDown, enabled = canMoveDown, modifier = Modifier.size(32.dp)) {
                    Icon(Icons.Rounded.ArrowDownward, contentDescription = "下移", modifier = Modifier.size(16.dp))
                }
                IconButton(onClick = onEdit, modifier = Modifier.size(32.dp)) {
                    Icon(Icons.Rounded.Edit, contentDescription = "编辑", modifier = Modifier.size(16.dp))
                }
                IconButton(onClick = onDelete, enabled = canDelete, modifier = Modifier.size(32.dp)) {
                    Icon(Icons.Rounded.DeleteOutline, contentDescription = "删除", modifier = Modifier.size(16.dp))
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun TeamDetailEditor(
    team: TeamConfig,
    portraits: Map<Int, ImageBitmap>,
    onChange: (TeamConfig) -> Unit,
    onClose: () -> Unit,
) {
    Column(
        modifier = Modifier
            .fillMaxWidth()
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 16.dp)
            .padding(bottom = 28.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = "编队详情 · #${team.teamNumber}",
                style = MaterialTheme.typography.titleLarge,
                fontWeight = FontWeight.Bold,
                modifier = Modifier.weight(1f),
            )
            TextButton(onClick = onClose) { Text("完成") }
        }

        // Basic settings
        IntStepperRow(
            title = "游戏内编队序号",
            value = team.teamNumber,
            range = 1..40,
            valueFormatter = { "#$it" },
            onValueChange = { onChange(team.copy(teamNumber = it)) },
        )
        OutlinedTextField(
            value = team.remark,
            onValueChange = { onChange(team.copy(remark = it)) },
            label = { Text("编队备注名") },
            singleLine = true,
            modifier = Modifier.fillMaxWidth(),
        )
        OutlinedTextField(
            value = team.teamCode,
            onValueChange = { onChange(team.copy(teamCode = it)) },
            label = { Text("编队代码 (team_code)") },
            singleLine = true,
            modifier = Modifier.fillMaxWidth(),
        )

        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Text("主体系标签", style = MaterialTheme.typography.titleSmall, fontWeight = FontWeight.SemiBold)
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                AalcCatalog.ARCHETYPES.forEach { arch ->
                    FilterChip(
                        selected = team.archetype == arch,
                        onClick = { onChange(team.copy(archetype = arch)) },
                        label = { Text(arch) },
                    )
                }
            }
        }

        HorizontalDivider()

        // 12 Sinners 2x6 portrait grid (AALC layout)
        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    "12 罪人出战点选与顺序 (${team.sinnersOrder.size}/12)",
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    modifier = Modifier.weight(1f),
                )
                TextButton(
                    onClick = { onChange(team.copy(sinnersOrder = (1..12).toList())) },
                    contentPadding = PaddingValues(horizontal = 8.dp),
                ) {
                    Text("按默认1-12全选")
                }
                TextButton(
                    onClick = { onChange(team.copy(sinnersOrder = emptyList())) },
                    contentPadding = PaddingValues(horizontal = 8.dp),
                ) {
                    Text("清空")
                }
            }

            val rows = listOf(
                AalcCatalog.SINNERS.subList(0, 6),
                AalcCatalog.SINNERS.subList(6, 12),
            )
            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                rows.forEach { rowSinners ->
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        rowSinners.forEach { (id, name) ->
                            val orderIdx = team.sinnersOrder.indexOf(id)
                            val orderNum = if (orderIdx >= 0) orderIdx + 1 else null
                            SinnerPortraitCard(
                                sinnerId = id,
                                name = name,
                                portrait = portraits[id],
                                orderNumber = orderNum,
                                onClick = {
                                    val updated = if (orderNum != null) {
                                        team.sinnersOrder.filterNot { it == id }
                                    } else {
                                        team.sinnersOrder + id
                                    }
                                    onChange(team.copy(sinnersOrder = updated))
                                },
                                modifier = Modifier.weight(1f),
                            )
                        }
                    }
                }
            }
        }

        HorizontalDivider()

        // Starlight bonuses & Starting Gift
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            var lastTappedBonusIdx by remember { mutableStateOf<Int?>(null) }
            val totalStarlightCost = AalcCatalog.STARLIGHT_BONUS_COSTS.indices.sumOf { idx ->
                val lvl = team.starlightBonuses.getOrElse(idx) { 0 }.coerceIn(0, 3)
                AalcCatalog.STARLIGHT_BONUS_COSTS[idx] * lvl
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = "开局星光加成 (总消耗: $totalStarlightCost)",
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = "两行五列 · 点击循环: 关 / 基础 / + / ++",
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                TextButton(
                    onClick = { onChange(team.copy(starlightBonuses = List(10) { 1 })) },
                    contentPadding = PaddingValues(horizontal = 8.dp),
                ) {
                    Text("全选基础")
                }
                TextButton(
                    onClick = { onChange(team.copy(starlightBonuses = List(10) { 0 })) },
                    contentPadding = PaddingValues(horizontal = 8.dp),
                ) {
                    Text("清空")
                }
            }

            val tipIdx = lastTappedBonusIdx ?: team.starlightBonuses.indexOfFirst { it > 0 }.takeIf { it >= 0 }
            if (tipIdx != null && tipIdx in AalcCatalog.STARLIGHT_BONUS_TIPS.indices) {
                Surface(
                    shape = RoundedCornerShape(8.dp),
                    color = MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.6f),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = "${AalcCatalog.STARLIGHT_BONUS_NAMES[tipIdx]}：${AalcCatalog.STARLIGHT_BONUS_TIPS[tipIdx]}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                    )
                }
            }

            // Exact AALC 2 rows x 5 columns grid
            val starlightRows = listOf(0..4, 5..9)
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                starlightRows.forEach { range ->
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        range.forEach { idx ->
                            val level = team.starlightBonuses.getOrElse(idx) { 0 }.coerceIn(0, 3)
                            val baseCost = AalcCatalog.STARLIGHT_BONUS_COSTS[idx]
                            StarlightBonusTile(
                                name = AalcCatalog.STARLIGHT_BONUS_NAMES[idx],
                                baseCost = baseCost,
                                level = level,
                                onClick = {
                                    lastTappedBonusIdx = idx
                                    val next = (level + 1) % 4
                                    val updatedList = team.starlightBonuses.toMutableList().apply {
                                        while (size < 10) add(0)
                                        set(idx, next)
                                    }
                                    onChange(team.copy(starlightBonuses = updatedList))
                                },
                                modifier = Modifier.weight(1f),
                            )
                        }
                    }
                }
            }

            SettingSwitchRow(
                title = "开局星光换钱 (use_starlight)",
                checked = team.useStarlight,
                onCheckedChange = { onChange(team.copy(useStarlight = it)) },
            )
            SettingSwitchRow(
                title = "观测饰品 (observe_ego_gift)",
                checked = team.observeEgoGift,
                onCheckedChange = { onChange(team.copy(observeEgoGift = it)) },
            )

            Text(
                "开局饰品体系",
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.Medium,
            )
            Text(
                "「跟随队伍」使用上方主体系；选择具体体系则覆盖开局饰品标签页。",
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                FilterChip(
                    selected = team.startingGiftArchetype.isBlank(),
                    onClick = { onChange(team.copy(startingGiftArchetype = "")) },
                    label = { Text("跟随队伍") },
                )
                AalcCatalog.ARCHETYPES.forEach { arch ->
                    FilterChip(
                        selected = team.startingGiftArchetype == arch,
                        onClick = { onChange(team.copy(startingGiftArchetype = arch)) },
                        label = { Text(arch) },
                    )
                }
            }

            Text("开局饰品选择顺序 (点击切换 1 / 2 / 3)", style = MaterialTheme.typography.bodyMedium, fontWeight = FontWeight.Medium)
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                listOf(1, 2, 3).forEach { slot ->
                    val pos = team.startingGiftOrder.indexOf(slot)
                    val selected = pos >= 0
                    FilterChip(
                        selected = selected,
                        onClick = {
                            val updated = if (selected) {
                                team.startingGiftOrder.filterNot { it == slot }
                            } else {
                                team.startingGiftOrder + slot
                            }
                            onChange(team.copy(startingGiftOrder = updated))
                        },
                        label = { Text(if (selected) "第${pos + 1}选: #$slot" else "饰品 #$slot") },
                    )
                }
            }
        }

        HorizontalDivider()

        // Shop & Fusion Strategy
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Text("商店与合成策略", style = MaterialTheme.typography.titleSmall, fontWeight = FontWeight.SemiBold)
            SettingSwitchRow("商店治疗", team.shopHeal, { onChange(team.copy(shopHeal = it)) })
            SettingSwitchRow("商店购买", team.shopBuy, { onChange(team.copy(shopBuy = it)) })
            SettingSwitchRow("商店合成", team.shopFusion, { onChange(team.copy(shopFusion = it)) })
            SettingSwitchRow("商店出售", team.shopSell, { onChange(team.copy(shopSell = it)) })
            SettingSwitchRow("商店强化", team.shopEnhance, { onChange(team.copy(shopEnhance = it)) })
            SettingSwitchRow("仅激进合成", team.aggressiveFusionOnly, { onChange(team.copy(aggressiveFusionOnly = it)) })
            SettingSwitchRow("保留体系饰品", team.keepArchetypeGifts, { onChange(team.copy(keepArchetypeGifts = it)) })

            IntStepperRow(
                title = "定向刷新次数 (max_keyword_refresh)",
                value = team.maxKeywordRefresh,
                range = 0..10,
                onValueChange = { onChange(team.copy(maxKeywordRefresh = it)) },
            )
            IntStepperRow(
                title = "普通刷新次数 (max_normal_refresh)",
                value = team.maxNormalRefresh,
                range = 0..10,
                onValueChange = { onChange(team.copy(maxNormalRefresh = it)) },
            )

            Text("忽略商店楼层 (F1~F5)", style = MaterialTheme.typography.bodyMedium, fontWeight = FontWeight.Medium)
            Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                (1..5).forEach { floor ->
                    val ignored = floor in team.ignoredShopFloors
                    FilterChip(
                        selected = ignored,
                        onClick = {
                            val next = if (ignored) {
                                team.ignoredShopFloors - floor
                            } else {
                                (team.ignoredShopFloors + floor).sorted()
                            }
                            onChange(team.copy(ignoredShopFloors = next))
                        },
                        label = { Text("F$floor") },
                    )
                }
            }

            SettingSwitchRow(
                title = "技能替换",
                checked = team.skillReplaceEnabled,
                onCheckedChange = { onChange(team.copy(skillReplaceEnabled = it)) },
            )
            if (team.skillReplaceEnabled) {
                Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                    AalcCatalog.SKILL_REPLACE_MODES.forEach { mode ->
                        FilterChip(
                            selected = team.skillReplaceMode == mode,
                            onClick = { onChange(team.copy(skillReplaceMode = mode)) },
                            label = { Text(mode) },
                        )
                    }
                }
            }

            Text("弃置饰品体系 (多选)", style = MaterialTheme.typography.bodyMedium, fontWeight = FontWeight.Medium)
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                AalcCatalog.ARCHETYPES.forEach { arch ->
                    val selected = arch in team.discardGiftArchetypes
                    FilterChip(
                        selected = selected,
                        onClick = {
                            val next = if (selected) {
                                team.discardGiftArchetypes - arch
                            } else {
                                team.discardGiftArchetypes + arch
                            }
                            onChange(team.copy(discardGiftArchetypes = next))
                        },
                        label = { Text(arch) },
                    )
                }
            }
        }

        HorizontalDivider()

        // Combat & Advanced
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Text("战斗与进阶", style = MaterialTheme.typography.titleSmall, fontWeight = FontWeight.SemiBold)
            SettingSwitchRow(
                title = "避免 3 技能 (avoid_skill_3)",
                checked = team.avoidSkill3,
                onCheckedChange = { onChange(team.copy(avoidSkill3 = it)) },
            )
            SettingSwitchRow(
                title = "首回合全员防御 (defense_first_round)",
                checked = team.defenseFirstRound,
                onCheckedChange = { onChange(team.copy(defenseFirstRound = it)) },
            )
            SettingSwitchRow(
                title = "每层重新编队",
                checked = team.reselectTeamEveryFloor,
                onCheckedChange = { onChange(team.copy(reselectTeamEveryFloor = it)) },
            )
            IntStepperRow(
                title = "第 N 层转困难 (normal_to_hard_floor)",
                value = team.normalToHardFloor,
                range = 0..5,
                valueFormatter = { if (it == 0) "不转换" else "F$it" },
                onValueChange = { onChange(team.copy(normalToHardFloor = it)) },
            )
        }
    }
}

@Composable
private fun StarlightBonusTile(
    name: String,
    baseCost: Int,
    level: Int,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val colors = AalcTheme.colors
    val active = level > 0
    val displayCost = if (active) baseCost * level else baseCost
    val levelTag = when (level) {
        1 -> "基础"
        2 -> "+"
        3 -> "++"
        else -> "关"
    }
    val containerColor = when (level) {
        1 -> MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.72f)
        2 -> MaterialTheme.colorScheme.primaryContainer
        3 -> MaterialTheme.colorScheme.tertiaryContainer
        else -> colors.chipBg
    }
    val contentColor = when (level) {
        3 -> MaterialTheme.colorScheme.onTertiaryContainer
        1, 2 -> MaterialTheme.colorScheme.onPrimaryContainer
        else -> MaterialTheme.colorScheme.onSurface
    }
    val borderColor = when {
        level == 3 -> MaterialTheme.colorScheme.tertiary
        active -> MaterialTheme.colorScheme.primary
        else -> colors.cardBorder
    }

    Column(
        modifier = modifier
            .height(68.dp)
            .clip(RoundedCornerShape(10.dp))
            .background(containerColor)
            .border(if (active) 1.5.dp else 1.dp, borderColor, RoundedCornerShape(10.dp))
            .clickable(onClick = onClick)
            .padding(horizontal = 4.dp, vertical = 5.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.SpaceBetween,
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.End,
        ) {
            Text(
                text = "✦$displayCost",
                fontSize = 9.sp,
                fontWeight = FontWeight.Bold,
                color = when {
                    level == 3 -> MaterialTheme.colorScheme.tertiary
                    active -> MaterialTheme.colorScheme.primary
                    else -> colors.mutedText
                },
                lineHeight = 10.sp,
            )
        }
        Text(
            text = name,
            fontSize = 10.sp,
            fontWeight = if (active) FontWeight.SemiBold else FontWeight.Medium,
            color = contentColor,
            maxLines = 2,
            lineHeight = 12.sp,
            textAlign = TextAlign.Center,
            overflow = TextOverflow.Ellipsis,
        )
        Box(
            modifier = Modifier
                .clip(RoundedCornerShape(4.dp))
                .background(
                    when {
                        level == 3 -> MaterialTheme.colorScheme.tertiary
                        active -> MaterialTheme.colorScheme.primary
                        else -> MaterialTheme.colorScheme.outline.copy(alpha = 0.25f)
                    },
                )
                .padding(horizontal = 6.dp, vertical = 1.dp),
        ) {
            Text(
                text = levelTag,
                fontSize = 9.sp,
                fontWeight = FontWeight.Bold,
                color = when {
                    level == 3 -> MaterialTheme.colorScheme.onTertiary
                    active -> MaterialTheme.colorScheme.onPrimary
                    else -> colors.mutedText
                },
                lineHeight = 11.sp,
            )
        }
    }
}

private object SinnerPortraitCache {
    val map = ConcurrentHashMap<Int, ImageBitmap>()
}

@Composable
private fun rememberSinnerPortraits(
    resourceDir: String,
    uiAssetsReady: Boolean,
): Map<Int, ImageBitmap> {
    val context = LocalContext.current
    var loaded by remember { mutableStateOf<Map<Int, ImageBitmap>>(SinnerPortraitCache.map.toMap()) }

    LaunchedEffect(resourceDir, uiAssetsReady) {
        val result = withContext(Dispatchers.IO) {
            val bundledUiDir = File(context.filesDir, "aalc").absolutePath
            val baseDirs = listOfNotNull(
                bundledUiDir,
                resourceDir.trim().takeIf { it.isNotEmpty() },
                "/data/local/tmp/aalc",
            ).distinct()

            for (id in 1..12) {
                if (SinnerPortraitCache.map.containsKey(id)) continue
                val fileName = String.format(Locale.US, "ui/sinner/sinner_%02d.png", id)
                val file = baseDirs.asSequence()
                    .map { File(it, fileName) }
                    .firstOrNull { it.exists() && it.canRead() }
                if (file != null) {
                    runCatching { BitmapFactory.decodeFile(file.absolutePath) }
                        .getOrNull()
                        ?.asImageBitmap()
                        ?.let { SinnerPortraitCache.map[id] = it }
                }
            }
            SinnerPortraitCache.map.toMap()
        }
        loaded = result
    }

    return loaded
}

@Composable
private fun SinnerPortraitCard(
    sinnerId: Int,
    name: String,
    portrait: ImageBitmap?,
    orderNumber: Int?,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val colors = AalcTheme.colors
    val selected = orderNumber != null
    val primaryColor = MaterialTheme.colorScheme.primary
    val desaturatedFilter = remember {
        ColorFilter.colorMatrix(ColorMatrix().apply { setToSaturation(0.15f) })
    }

    Box(
        modifier = modifier
            .aspectRatio(0.78f)
            .clip(RoundedCornerShape(8.dp))
            .background(MaterialTheme.colorScheme.surfaceContainerHigh)
            .border(
                width = if (selected) 2.dp else 1.dp,
                color = if (selected) primaryColor else colors.cardBorder,
                shape = RoundedCornerShape(8.dp),
            )
            .clickable(onClick = onClick),
    ) {
        if (portrait != null) {
            Image(
                bitmap = portrait,
                contentDescription = "$sinnerId $name",
                contentScale = ContentScale.Crop,
                colorFilter = if (selected) null else desaturatedFilter,
                modifier = Modifier.fillMaxSize(),
            )
        } else {
            // Theme-aware fallback card when portrait PNG isn't on disk yet
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(
                        Brush.verticalGradient(
                            colors = if (selected) {
                                listOf(
                                    MaterialTheme.colorScheme.primaryContainer,
                                    MaterialTheme.colorScheme.surfaceContainerHigh,
                                )
                            } else {
                                listOf(
                                    MaterialTheme.colorScheme.surfaceContainerHigh,
                                    MaterialTheme.colorScheme.surfaceContainer,
                                )
                            },
                        ),
                    ),
                contentAlignment = Alignment.Center,
            ) {
                Text(
                    text = String.format(Locale.US, "%02d", sinnerId),
                    color = if (selected) primaryColor else colors.mutedText,
                    fontSize = 18.sp,
                    fontWeight = FontWeight.Bold,
                )
            }
        }

        if (!selected && portrait != null) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(Color.Black.copy(alpha = if (colors.isDark) 0.45f else 0.25f)),
            )
        }

        if (orderNumber != null) {
            Box(
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .padding(3.dp)
                    .size(18.dp)
                    .clip(CircleShape)
                    .background(primaryColor),
                contentAlignment = Alignment.Center,
            ) {
                Text(
                    text = orderNumber.toString(),
                    color = MaterialTheme.colorScheme.onPrimary,
                    fontSize = 10.sp,
                    fontWeight = FontWeight.ExtraBold,
                )
            }
        }

        Box(
            modifier = Modifier
                .align(Alignment.BottomCenter)
                .fillMaxWidth()
                .background(
                    if (portrait != null) {
                        Brush.verticalGradient(
                            colors = listOf(Color.Transparent, Color.Black.copy(alpha = 0.82f)),
                        )
                    } else {
                        Brush.verticalGradient(
                            colors = listOf(
                                Color.Transparent,
                                MaterialTheme.colorScheme.surfaceContainerHighest.copy(alpha = 0.92f),
                            ),
                        )
                    },
                )
                .padding(horizontal = 2.dp, vertical = 3.dp),
            contentAlignment = Alignment.Center,
        ) {
            Text(
                text = name,
                color = when {
                    portrait != null && selected -> Color.White
                    portrait != null -> Color(0xFFD1D5DB)
                    selected -> MaterialTheme.colorScheme.onSurface
                    else -> colors.mutedText
                },
                fontSize = 9.sp,
                fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                textAlign = TextAlign.Center,
            )
        }
    }
}

@Composable
private fun MiniSinnerBadge(
    sinnerId: Int,
    orderNumber: Int,
    name: String,
    portrait: ImageBitmap?,
) {
    Box(
        modifier = Modifier
            .size(width = 30.dp, height = 38.dp)
            .clip(RoundedCornerShape(6.dp))
            .background(
                if (portrait != null) {
                    MaterialTheme.colorScheme.surfaceContainerHigh
                } else {
                    MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.65f)
                },
            )
            .border(1.dp, MaterialTheme.colorScheme.primary.copy(alpha = 0.65f), RoundedCornerShape(6.dp)),
    ) {
        if (portrait != null) {
            Image(
                bitmap = portrait,
                contentDescription = name,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
        } else {
            Box(
                modifier = Modifier.fillMaxSize(),
                contentAlignment = Alignment.Center,
            ) {
                Text(
                    text = name.take(1),
                    color = MaterialTheme.colorScheme.onPrimaryContainer,
                    fontSize = 11.sp,
                    fontWeight = FontWeight.SemiBold,
                )
            }
        }
        Box(
            modifier = Modifier
                .align(Alignment.TopEnd)
                .padding(1.dp)
                .size(13.dp)
                .clip(CircleShape)
                .background(MaterialTheme.colorScheme.primary),
            contentAlignment = Alignment.Center,
        ) {
            Text(
                text = orderNumber.toString(),
                color = MaterialTheme.colorScheme.onPrimary,
                fontSize = 8.sp,
                fontWeight = FontWeight.Bold,
            )
        }
    }
}
