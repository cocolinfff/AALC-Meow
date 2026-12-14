package io.github.aalc.android.app.data

import android.content.Context
import io.github.aalc.android.app.model.AalcCatalog
import io.github.aalc.android.app.model.AalcConfig
import io.github.aalc.android.app.model.TeamConfig
import io.github.aalc.android.app.model.ThemePackEntry
import io.github.aalc.android.ipc.DaemonConstants
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * Persistent JSON repository backed by `context.filesDir/aalc_config.json`.
 * Also reads `/data/local/tmp/aalc/assets/theme_pack_list.json` when readable
 * on the device, preserving exact key order with a curated fallback list.
 */
class ConfigRepository(private val context: Context) {

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val configFile = File(context.filesDir, CONFIG_FILE_NAME)

    private val _config = MutableStateFlow(loadSync())
    val config: StateFlow<AalcConfig> = _config.asStateFlow()

    private val _themePacks = MutableStateFlow(AalcCatalog.FALLBACK_THEME_PACKS)
    val themePacks: StateFlow<List<ThemePackEntry>> = _themePacks.asStateFlow()

    init {
        reloadThemePacks(_config.value.resourceDir)
    }

    fun update(transform: (AalcConfig) -> AalcConfig) {
        var updatedSnapshot: AalcConfig? = null
        _config.update { current ->
            transform(current).also { updatedSnapshot = it }
        }
        updatedSnapshot?.let { snapshot ->
            scope.launch { saveSync(snapshot) }
        }
    }

    fun reloadThemePacks(resourceDir: String = _config.value.resourceDir) {
        scope.launch {
            val loaded = loadThemePacksFromDisk(resourceDir)
            withContext(Dispatchers.Main) {
                _themePacks.value = loaded
            }
        }
    }

    private fun loadThemePacksFromDisk(resourceDir: String): List<ThemePackEntry> {
        val base = resourceDir.trim().ifBlank { DaemonConstants.RESOURCE_DIR }
        val candidates = listOf(
            File(context.filesDir, "aalc/assets/theme_pack_list.json"),
            File(base, "assets/theme_pack_list.json"),
            File(DaemonConstants.RESOURCE_DIR, "assets/theme_pack_list.json"),
        ).distinctBy { it.absolutePath }
        val file = candidates.firstOrNull { it.exists() && it.canRead() }
            ?: return AalcCatalog.FALLBACK_THEME_PACKS
        return runCatching {
            val text = file.readText()
            val root = JSONObject(text)
            val parsed = mutableListOf<ThemePackEntry>()

            // Support both `{ "normal": {...}, "hard": {...} }` and flat `{ "pack_name": ... }`
            if (root.has("normal") || root.has("hard")) {
                parsePackGroup(root.opt("normal"), isHard = false, out = parsed)
                parsePackGroup(root.opt("hard"), isHard = true, out = parsed)
            } else {
                val keys = root.keys()
                while (keys.hasNext()) {
                    val key = keys.next()
                    val v = root.opt(key)
                    when (v) {
                        is JSONObject -> {
                            parsed += ThemePackEntry(
                                id = key,
                                nameCn = v.optString("cn", v.optString("name_cn", key)),
                                nameEn = v.optString("en", v.optString("name_en", key)),
                                isHard = v.optBoolean("hard", false),
                                defaultWeight = v.optInt("weight", 0),
                            )
                        }
                        is Number -> {
                            parsed += ThemePackEntry(
                                id = key,
                                nameCn = key,
                                nameEn = key,
                                isHard = false,
                                defaultWeight = v.toInt(),
                            )
                        }
                        is String -> {
                            parsed += ThemePackEntry(
                                id = key,
                                nameCn = v,
                                nameEn = key,
                                isHard = false,
                            )
                        }
                    }
                }
            }
            if (parsed.isEmpty()) AalcCatalog.FALLBACK_THEME_PACKS else parsed
        }.getOrDefault(AalcCatalog.FALLBACK_THEME_PACKS)
    }

    private fun parsePackGroup(node: Any?, isHard: Boolean, out: MutableList<ThemePackEntry>) {
        when (node) {
            is JSONObject -> {
                val keys = node.keys()
                while (keys.hasNext()) {
                    val key = keys.next()
                    val entry = node.opt(key)
                    if (entry is JSONObject) {
                        out += ThemePackEntry(
                            id = key,
                            nameCn = entry.optString("cn", entry.optString("name_cn", key)),
                            nameEn = entry.optString("en", entry.optString("name_en", key)),
                            isHard = isHard,
                            defaultWeight = entry.optInt("weight", 0),
                        )
                    } else {
                        out += ThemePackEntry(
                            id = key,
                            nameCn = (entry as? String) ?: key,
                            nameEn = key,
                            isHard = isHard,
                            defaultWeight = (entry as? Number)?.toInt() ?: 0,
                        )
                    }
                }
            }
            is JSONArray -> {
                for (i in 0 until node.length()) {
                    val item = node.opt(i)
                    if (item is JSONObject) {
                        val id = item.optString("id", item.optString("name", "pack_$i"))
                        out += ThemePackEntry(
                            id = id,
                            nameCn = item.optString("cn", item.optString("name_cn", id)),
                            nameEn = item.optString("en", item.optString("name_en", id)),
                            isHard = isHard,
                            defaultWeight = item.optInt("weight", 0),
                        )
                    } else if (item is String) {
                        out += ThemePackEntry(id = item, nameCn = item, nameEn = item, isHard = isHard)
                    }
                }
            }
        }
    }

    private fun loadSync(): AalcConfig {
        if (!configFile.exists()) return AalcConfig()
        return runCatching {
            val json = JSONObject(configFile.readText())
            decodeConfig(json)
        }.getOrDefault(AalcConfig())
    }

    @Synchronized
    private fun saveSync(config: AalcConfig) {
        runCatching {
            val tmp = File(configFile.parentFile, "${CONFIG_FILE_NAME}.tmp")
            tmp.writeText(encodeConfig(config).toString(2))
            if (!tmp.renameTo(configFile)) {
                configFile.writeText(encodeConfig(config).toString(2))
                tmp.delete()
            }
        }
    }

    fun toConfigJson(config: AalcConfig = _config.value): String =
        encodeConfig(config).toString()

    private fun encodeConfig(c: AalcConfig): JSONObject = JSONObject().apply {
        put("daily_task", c.dailyTask)
        put("skip_enkephalin", c.skipEnkephalin)
        put("exp_enabled", c.expEnabled)
        put("thread_enabled", c.threadEnabled)
        put("lunacy_refresh_count", c.lunacyRefreshCount)
        put("set_EXP_count", c.expCount)
        put("set_thread_count", c.threadCount)
        put("use_continuous_combat", c.useContinuousCombat)
        put("continuous_combat_count", c.continuousCombatCount)
        put("daily_teams", c.dailyTeams)
        put("select_team_by_order", c.selectTeamByOrder)

        put("get_reward", c.getReward)
        put("claim_mission_reward", c.claimMissionReward)
        put("claim_pass_reward", c.claimPassReward)
        put("claim_mail_reward", c.claimMailReward)

        put("mirror", c.mirror)
        put("set_mirror_count", c.mirrorCount)
        put("hard_mirror", c.hardMirror)
        put("floor_3_exit", c.floor3Exit)
        put("infinite_dungeons", c.infiniteDungeons)
        put("no_weekly_bonuses", c.noWeeklyBonuses)
        put("hard_mirror_single_bonuses", c.hardMirrorSingleBonuses)
        put("save_rewards", c.saveRewards)
        put("floor_5_event_pack_mode", c.floor5EventPackMode)
        put("fight_to_last_man", c.fightToLastMan)
        put("not_skip_whitegossypium", c.notSkipWhiteGossypium)
        put("mirror_keyboard_navigation", c.mirrorKeyboardNavigation)
        put("mirror_keyboard_simple_pathfinding", c.mirrorKeyboardSimplePathfinding)

        put("teams_active_queue", JSONArray().apply {
            c.teamsActiveQueue.forEach { put(encodeTeam(it)) }
        })

        put("preferred_thresholds", c.preferredThresholds)
        put("theme_pack_weights", JSONObject().apply {
            c.themePackWeights.forEach { (k, v) -> put(k, v) }
        })

        put("display_width", c.displayWidth)
        put("display_height", c.displayHeight)
        put("display_dpi", c.displayDpi)
        put("game_package", c.gamePackage)
        put("resource_dir", c.resourceDir)
        put("screenshot_interval", c.screenshotIntervalMs)
        put("task_stall_timeout", c.taskStallTimeoutSec)
        put("auto_hard_mirror", c.autoHardMirrorThursday)
        put("keep_screen_on", c.keepScreenOn)
        put("update_manifest_url", c.updateManifestUrl)
        put("update_mirror_prefix", c.updateMirrorPrefix)
    }

    private fun decodeConfig(j: JSONObject): AalcConfig {
        val defaults = AalcConfig()
        val teamsJson = j.optJSONArray("teams_active_queue")
        val teams = if (teamsJson != null && teamsJson.length() > 0) {
            (0 until teamsJson.length()).mapNotNull { idx ->
                teamsJson.optJSONObject(idx)?.let(::decodeTeam)
            }.ifEmpty { defaults.teamsActiveQueue }
        } else {
            defaults.teamsActiveQueue
        }

        val weightsObj = j.optJSONObject("theme_pack_weights")
        val weights = buildMap {
            if (weightsObj != null) {
                val keys = weightsObj.keys()
                while (keys.hasNext()) {
                    val key = keys.next()
                    put(key, weightsObj.optInt(key, 0))
                }
            }
        }

        return AalcConfig(
            dailyTask = j.optBoolean("daily_task", defaults.dailyTask),
            skipEnkephalin = j.optBoolean("skip_enkephalin", defaults.skipEnkephalin),
            expEnabled = j.optBoolean("exp_enabled", defaults.expEnabled),
            threadEnabled = j.optBoolean("thread_enabled", defaults.threadEnabled),
            lunacyRefreshCount = j.optInt("lunacy_refresh_count", defaults.lunacyRefreshCount).coerceIn(0, 3),
            expCount = j.optInt("set_EXP_count", defaults.expCount).coerceIn(0, 99),
            threadCount = j.optInt("set_thread_count", defaults.threadCount).coerceIn(0, 99),
            useContinuousCombat = j.optBoolean("use_continuous_combat", defaults.useContinuousCombat),
            continuousCombatCount = j.optInt("continuous_combat_count", defaults.continuousCombatCount).coerceIn(1, 20),
            dailyTeams = j.optInt("daily_teams", defaults.dailyTeams).coerceIn(1, 40),
            selectTeamByOrder = j.optBoolean("select_team_by_order", defaults.selectTeamByOrder),
            getReward = j.optBoolean("get_reward", defaults.getReward),
            claimMissionReward = j.optBoolean("claim_mission_reward", defaults.claimMissionReward),
            claimPassReward = j.optBoolean("claim_pass_reward", defaults.claimPassReward),
            claimMailReward = j.optBoolean("claim_mail_reward", defaults.claimMailReward),
            mirror = j.optBoolean("mirror", defaults.mirror),
            mirrorCount = j.optInt("set_mirror_count", defaults.mirrorCount).coerceIn(1, 99),
            hardMirror = j.optBoolean("hard_mirror", defaults.hardMirror),
            floor3Exit = j.optBoolean("floor_3_exit", defaults.floor3Exit),
            infiniteDungeons = j.optBoolean("infinite_dungeons", defaults.infiniteDungeons),
            noWeeklyBonuses = j.optBoolean("no_weekly_bonuses", defaults.noWeeklyBonuses),
            hardMirrorSingleBonuses = j.optBoolean("hard_mirror_single_bonuses", defaults.hardMirrorSingleBonuses),
            saveRewards = j.optBoolean("save_rewards", defaults.saveRewards),
            floor5EventPackMode = j.optString("floor_5_event_pack_mode", defaults.floor5EventPackMode),
            fightToLastMan = j.optBoolean("fight_to_last_man", defaults.fightToLastMan),
            notSkipWhiteGossypium = j.optBoolean("not_skip_whitegossypium", defaults.notSkipWhiteGossypium),
            mirrorKeyboardNavigation = j.optBoolean("mirror_keyboard_navigation", defaults.mirrorKeyboardNavigation),
            mirrorKeyboardSimplePathfinding = j.optBoolean(
                "mirror_keyboard_simple_pathfinding",
                defaults.mirrorKeyboardSimplePathfinding,
            ),
            teamsActiveQueue = teams,
            preferredThresholds = j.optInt("preferred_thresholds", defaults.preferredThresholds).coerceIn(-2, 5),
            themePackWeights = weights,
            displayWidth = j.optInt("display_width", defaults.displayWidth),
            displayHeight = j.optInt("display_height", defaults.displayHeight),
            displayDpi = j.optInt("display_dpi", defaults.displayDpi),
            gamePackage = j.optString("game_package", defaults.gamePackage),
            resourceDir = j.optString("resource_dir", defaults.resourceDir),
            screenshotIntervalMs = j.optInt("screenshot_interval", defaults.screenshotIntervalMs).coerceIn(100, 5000),
            taskStallTimeoutSec = j.optInt("task_stall_timeout", defaults.taskStallTimeoutSec).coerceIn(30, 1800),
            autoHardMirrorThursday = j.optBoolean("auto_hard_mirror", defaults.autoHardMirrorThursday),
            keepScreenOn = j.optBoolean("keep_screen_on", defaults.keepScreenOn),
            updateManifestUrl = j.optString("update_manifest_url", defaults.updateManifestUrl),
            updateMirrorPrefix = j.optString("update_mirror_prefix", defaults.updateMirrorPrefix),
        )
    }

    private fun encodeTeam(t: TeamConfig): JSONObject = JSONObject().apply {
        val archetypeIdx = AalcCatalog.ARCHETYPES.indexOf(t.archetype).coerceAtLeast(0)
        // An empty override means "跟随队伍体系" (follow the team's archetype): emit
        // -1 so the C++ `openingItemsSystem()` falls back to `archetype` exactly
        // like upstream `mirror.py:907-909`.
        val giftSystemIdx = if (t.startingGiftArchetype.isBlank()) {
            -1
        } else {
            AalcCatalog.ARCHETYPES.indexOf(t.startingGiftArchetype).coerceAtLeast(0)
        }
        val normalizedBonuses = List(10) { idx -> t.starlightBonuses.getOrElse(idx) { 0 }.coerceIn(0, 3) }
        val ignoreShopBools = (1..5).map { floor -> floor in t.ignoredShopFloors }

        put("id", t.id)
        put("enabled", t.enabled)
        put("team_number", t.teamNumber)
        put("remark", t.remark)
        put("archetype", archetypeIdx)
        put("sinners_order", JSONArray(t.sinnersOrder))
        put("starlight_bonuses", JSONArray(normalizedBonuses))
        put("use_starlight", t.useStarlight)
        put("opening_items_system", giftSystemIdx)
        put("opening_items_order", JSONArray(t.startingGiftOrder))
        put("starting_gift_archetype", t.startingGiftArchetype)
        put("starting_gift_order", JSONArray(t.startingGiftOrder))
        put("observe_ego_gift", t.observeEgoGift)
        put("shop_heal", t.shopHeal)
        put("shop_buy", t.shopBuy)
        put("shop_fuse", t.shopFusion)
        put("shop_fusion", t.shopFusion)
        put("shop_sell", t.shopSell)
        put("shop_enhance", t.shopEnhance)
        put("aggressive_fusion_only", t.aggressiveFusionOnly)
        put("keep_archetype_gifts", t.keepArchetypeGifts)
        put("max_keyword_refresh", t.maxKeywordRefresh)
        put("max_normal_refresh", t.maxNormalRefresh)
        put("ignore_shop", JSONArray(ignoreShopBools))
        put("ignored_shop_floors", JSONArray(t.ignoredShopFloors))
        put("skill_replace_enabled", t.skillReplaceEnabled)
        put("skill_replace_mode", t.skillReplaceMode)
        put("discard_gift_archetypes", JSONArray(t.discardGiftArchetypes))
        put("avoid_skill_3", t.avoidSkill3)
        put("defense_first_round", t.defenseFirstRound)
        put("reselect_team_every_floor", t.reselectTeamEveryFloor)
        put("normal_to_hard_floor", t.normalToHardFloor)
        put("team_code", t.teamCode)
    }

    private fun decodeTeam(j: JSONObject): TeamConfig {
        val d = TeamConfig.defaultTeam()
        val archetype = decodeArchetype(j.opt("archetype"), d.archetype)
        // `opening_items_system` == -1 (or absent / null) is "跟随队伍体系"; a
        // textual `starting_gift_archetype` is accepted too for older app builds.
        val giftSystemRaw = j.opt("opening_items_system")
        val giftArchetype = when (giftSystemRaw) {
            is Number -> if (giftSystemRaw.toInt() < 0) "" else decodeArchetype(giftSystemRaw, "")
            is String -> decodeArchetype(giftSystemRaw, "")
            else -> decodeArchetype(j.opt("starting_gift_archetype"), "")
        }
        val giftOrder = j.optJSONArray("opening_items_order")?.toIntList()
            ?: j.optJSONArray("starting_gift_order")?.toIntList()
            ?: d.startingGiftOrder
        val shopFuse = when {
            j.has("shop_fuse") -> j.optBoolean("shop_fuse", d.shopFusion)
            j.has("shop_fusion") -> j.optBoolean("shop_fusion", d.shopFusion)
            else -> d.shopFusion
        }
        val ignoredFloors = j.optJSONArray("ignored_shop_floors")?.toIntList()
            ?: j.optJSONArray("ignore_shop")?.let { arr ->
                (0 until minOf(5, arr.length())).mapNotNull { idx ->
                    if (arr.optBoolean(idx, false)) idx + 1 else null
                }
            }
            ?: d.ignoredShopFloors

        return TeamConfig(
            id = j.optString("id", d.id),
            enabled = j.optBoolean("enabled", d.enabled),
            teamNumber = j.optInt("team_number", d.teamNumber).coerceIn(1, 40),
            remark = j.optString("remark", d.remark),
            archetype = archetype,
            sinnersOrder = j.optJSONArray("sinners_order")?.toIntList() ?: d.sinnersOrder,
            starlightBonuses = (j.optJSONArray("starlight_bonuses")?.toIntList() ?: d.starlightBonuses)
                .let { list -> List(10) { idx -> list.getOrElse(idx) { 0 }.coerceIn(0, 3) } },
            useStarlight = j.optBoolean("use_starlight", d.useStarlight),
            startingGiftArchetype = giftArchetype,
            startingGiftOrder = giftOrder,
            observeEgoGift = j.optBoolean("observe_ego_gift", d.observeEgoGift),
            shopHeal = j.optBoolean("shop_heal", d.shopHeal),
            shopBuy = j.optBoolean("shop_buy", d.shopBuy),
            shopFusion = shopFuse,
            shopSell = j.optBoolean("shop_sell", d.shopSell),
            shopEnhance = j.optBoolean("shop_enhance", d.shopEnhance),
            aggressiveFusionOnly = j.optBoolean("aggressive_fusion_only", d.aggressiveFusionOnly),
            keepArchetypeGifts = j.optBoolean("keep_archetype_gifts", d.keepArchetypeGifts),
            maxKeywordRefresh = j.optInt("max_keyword_refresh", d.maxKeywordRefresh).coerceIn(0, 10),
            maxNormalRefresh = j.optInt("max_normal_refresh", d.maxNormalRefresh).coerceIn(0, 10),
            ignoredShopFloors = ignoredFloors,
            skillReplaceEnabled = j.optBoolean("skill_replace_enabled", d.skillReplaceEnabled),
            skillReplaceMode = j.optString("skill_replace_mode", d.skillReplaceMode),
            discardGiftArchetypes = j.optJSONArray("discard_gift_archetypes")?.toStringList() ?: d.discardGiftArchetypes,
            avoidSkill3 = j.optBoolean("avoid_skill_3", d.avoidSkill3),
            defenseFirstRound = j.optBoolean("defense_first_round", d.defenseFirstRound),
            reselectTeamEveryFloor = j.optBoolean("reselect_team_every_floor", d.reselectTeamEveryFloor),
            normalToHardFloor = j.optInt("normal_to_hard_floor", d.normalToHardFloor).coerceIn(0, 5),
            teamCode = j.optString("team_code", d.teamCode),
        )
    }

    private fun decodeArchetype(raw: Any?, fallback: String): String = when (raw) {
        is Number -> AalcCatalog.ARCHETYPES.getOrElse(raw.toInt()) { fallback }
        is String -> raw.takeIf { it in AalcCatalog.ARCHETYPES }
            ?: raw.toIntOrNull()?.let { AalcCatalog.ARCHETYPES.getOrNull(it) }
            ?: fallback
        else -> fallback
    }

    private fun JSONArray.toIntList(): List<Int> =
        (0 until length()).map { optInt(it) }

    private fun JSONArray.toStringList(): List<String> =
        (0 until length()).mapNotNull { optString(it, null) }

    companion object {
        private const val CONFIG_FILE_NAME = "aalc_config.json"

        @Volatile
        private var instance: ConfigRepository? = null

        fun get(context: Context): ConfigRepository =
            instance ?: synchronized(this) {
                instance ?: ConfigRepository(context.applicationContext).also { instance = it }
            }
    }
}
