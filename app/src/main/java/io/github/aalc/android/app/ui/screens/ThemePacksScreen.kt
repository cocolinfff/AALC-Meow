package io.github.aalc.android.app.ui.screens

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.Add
import androidx.compose.material.icons.rounded.Clear
import androidx.compose.material.icons.rounded.CollectionsBookmark
import androidx.compose.material.icons.rounded.Remove
import androidx.compose.material.icons.rounded.Search
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import io.github.aalc.android.app.model.AalcConfig
import io.github.aalc.android.app.model.ThemePackEntry
import io.github.aalc.android.app.ui.components.IntStepperRow
import io.github.aalc.android.app.ui.components.SectionCard
import io.github.aalc.android.app.ui.components.StatusChip
import io.github.aalc.android.app.ui.theme.AalcTheme

@Composable
fun ThemePacksScreen(
    config: AalcConfig,
    themePacks: List<ThemePackEntry>,
    onUpdateConfig: ((AalcConfig) -> AalcConfig) -> Unit,
    modifier: Modifier = Modifier,
) {
    var showHard by remember { mutableStateOf(false) }
    var useEnglish by remember { mutableStateOf(false) }
    var query by remember { mutableStateOf("") }

    val filtered = remember(themePacks, showHard, query) {
        val q = query.trim().lowercase()
        themePacks.filter { pack ->
            pack.isHard == showHard && (
                q.isEmpty() ||
                    pack.nameCn.lowercase().contains(q) ||
                    pack.nameEn.lowercase().contains(q) ||
                    pack.id.lowercase().contains(q)
                )
        }
    }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(12.dp),
        verticalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        item {
            SectionCard(
                title = "主题包权重与筛选",
                subtitle = "优先读取 APK 内置资源包（aalc_bundle.zip）与 /data/local/tmp/aalc/assets/theme_pack_list.json，缺失时使用内置列表。",
                icon = Icons.Rounded.CollectionsBookmark,
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    FilterChip(
                        selected = !showHard,
                        onClick = { showHard = false },
                        label = { Text("普通 (Normal)") },
                    )
                    FilterChip(
                        selected = showHard,
                        onClick = { showHard = true },
                        label = { Text("困难 (Hard)") },
                    )
                    Spacer(Modifier.weight(1f))
                    FilterChip(
                        selected = !useEnglish,
                        onClick = { useEnglish = false },
                        label = { Text("中文") },
                    )
                    FilterChip(
                        selected = useEnglish,
                        onClick = { useEnglish = true },
                        label = { Text("EN") },
                    )
                }

                OutlinedTextField(
                    value = query,
                    onValueChange = { query = it },
                    placeholder = { Text("搜索主题包名称或 ID…") },
                    leadingIcon = { Icon(Icons.Rounded.Search, contentDescription = null) },
                    trailingIcon = {
                        if (query.isNotEmpty()) {
                            IconButton(onClick = { query = "" }) {
                                Icon(Icons.Rounded.Clear, contentDescription = "清空")
                            }
                        }
                    },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )

                IntStepperRow(
                    title = "偏好阈值 (preferred_thresholds)",
                    subtitle = "低于或等于该权重的主题包将被尽量避开",
                    value = config.preferredThresholds,
                    range = -2..5,
                    onValueChange = { v -> onUpdateConfig { it.copy(preferredThresholds = v) } },
                )
            }
        }

        items(filtered, key = { it.id }) { pack ->
            val weight = config.themePackWeights[pack.id] ?: pack.defaultWeight
            ThemePackRowCard(
                pack = pack,
                useEnglish = useEnglish,
                weight = weight,
                onWeightChange = { newWeight ->
                    val clamped = newWeight.coerceIn(-2, 5)
                    onUpdateConfig { cfg ->
                        val nextMap = cfg.themePackWeights.toMutableMap()
                        if (clamped == pack.defaultWeight) {
                            nextMap.remove(pack.id)
                        } else {
                            nextMap[pack.id] = clamped
                        }
                        cfg.copy(themePackWeights = nextMap)
                    }
                },
            )
        }

        item { Spacer(Modifier.height(12.dp)) }
    }
}

@Composable
private fun ThemePackRowCard(
    pack: ThemePackEntry,
    useEnglish: Boolean,
    weight: Int,
    onWeightChange: (Int) -> Unit,
) {
    val colors = AalcTheme.colors
    val displayTitle = if (useEnglish) pack.nameEn else pack.nameCn
    val displaySub = if (useEnglish) pack.nameCn else pack.nameEn

    val weightBg = when {
        weight <= -1 -> colors.dangerContainer
        weight >= 3 -> colors.successContainer
        weight >= 1 -> MaterialTheme.colorScheme.primaryContainer
        else -> colors.chipBg
    }
    val weightFg = when {
        weight <= -1 -> colors.onDangerContainer
        weight >= 3 -> colors.onSuccessContainer
        weight >= 1 -> MaterialTheme.colorScheme.onPrimaryContainer
        else -> colors.mutedText
    }

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        color = MaterialTheme.colorScheme.surface,
        border = BorderStroke(1.dp, colors.cardBorder),
        tonalElevation = if (colors.isDark) 0.dp else 1.dp,
        shadowElevation = if (colors.isDark) 0.dp else 1.dp,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 14.dp, vertical = 10.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = displayTitle,
                        style = MaterialTheme.typography.titleSmall,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = displaySub,
                        style = MaterialTheme.typography.bodySmall,
                        color = colors.mutedText,
                    )
                }

                StatusChip(
                    label = if (weight > 0) "+$weight" else "$weight",
                    containerColor = weightBg,
                    contentColor = weightFg,
                )

                FilledTonalIconButton(
                    onClick = { onWeightChange(weight - 1) },
                    enabled = weight > -2,
                    colors = IconButtonDefaults.filledTonalIconButtonColors(
                        containerColor = colors.chipBg,
                        contentColor = MaterialTheme.colorScheme.onSurface,
                    ),
                    modifier = Modifier.size(30.dp),
                ) {
                    Icon(Icons.Rounded.Remove, contentDescription = "减少权重", modifier = Modifier.size(16.dp))
                }
                FilledTonalIconButton(
                    onClick = { onWeightChange(weight + 1) },
                    enabled = weight < 5,
                    colors = IconButtonDefaults.filledTonalIconButtonColors(
                        containerColor = colors.chipBg,
                        contentColor = MaterialTheme.colorScheme.onSurface,
                    ),
                    modifier = Modifier.size(30.dp),
                ) {
                    Icon(Icons.Rounded.Add, contentDescription = "增加权重", modifier = Modifier.size(16.dp))
                }
            }

            Row(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                FilterChip(
                    selected = weight == -2,
                    onClick = { onWeightChange(-2) },
                    label = { Text("拉黑 -2") },
                )
                FilterChip(
                    selected = weight == 0,
                    onClick = { onWeightChange(0) },
                    label = { Text("默认 0") },
                )
                FilterChip(
                    selected = weight == 5,
                    onClick = { onWeightChange(5) },
                    label = { Text("优先 +5") },
                )
            }
        }
    }
}
