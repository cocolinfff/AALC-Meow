package io.github.aalc.android.app.model

import io.github.aalc.android.ipc.DaemonConstants
import java.util.UUID

/**
 * Canonical AALC configuration model persisted as `aalc_config.json`.
 * Mirrors AALC's farming, mirror dungeon teams, starlight, theme packs,
 * and runtime settings so the C++20 core engine can consume it directly.
 */
data class AalcConfig(
    // --- Tab 1: 日常任务 (Daily Tasks) ---
    val dailyTask: Boolean = true,
    val skipEnkephalin: Boolean = false,
    val expEnabled: Boolean = true,
    val threadEnabled: Boolean = true,
    val lunacyRefreshCount: Int = 0,
    val expCount: Int = 1,
    val threadCount: Int = 1,
    val useContinuousCombat: Boolean = false,
    val continuousCombatCount: Int = 1,
    val dailyTeams: Int = 1,
    /** 选择队伍方式：true = 按序号选择，false = 按队伍名称识别 (select_team_by_order). */
    val selectTeamByOrder: Boolean = true,

    // --- Tab 1: 领奖 (Rewards) ---
    val getReward: Boolean = true,
    val claimMissionReward: Boolean = true,
    val claimPassReward: Boolean = true,
    val claimMailReward: Boolean = false,

    // --- Tab 1: 自动镜牢总控 (Mirror Dungeon) ---
    val mirror: Boolean = false,
    val mirrorCount: Int = 1,
    val hardMirror: Boolean = false,
    val floor3Exit: Boolean = false,
    val infiniteDungeons: Boolean = false,
    val noWeeklyBonuses: Boolean = false,
    val hardMirrorSingleBonuses: Boolean = false,
    val saveRewards: Boolean = false,
    val floor5EventPackMode: String = "skip", // "select" | "skip"
    val fightToLastMan: Boolean = false,
    val notSkipWhiteGossypium: Boolean = false,
    val mirrorKeyboardNavigation: Boolean = false,
    val mirrorKeyboardSimplePathfinding: Boolean = false,

    // --- Tab 2: 镜牢编队队列 (Teams) ---
    val teamsActiveQueue: List<TeamConfig> = listOf(TeamConfig.defaultTeam()),

    // --- Tab 3: 主题包偏好 (Theme Packs) ---
    val preferredThresholds: Int = 0,
    val themePackWeights: Map<String, Int> = emptyMap(),

    // --- Tab 4: 连接、虚拟屏与运行设置 (Settings) ---
    val displayWidth: Int = DaemonConstants.VIRTUAL_WIDTH,
    val displayHeight: Int = DaemonConstants.VIRTUAL_HEIGHT,
    val displayDpi: Int = DaemonConstants.VIRTUAL_DPI,
    val gamePackage: String = DaemonConstants.LIMBUS_PACKAGE,
    val resourceDir: String = DaemonConstants.RESOURCE_DIR,
    val screenshotIntervalMs: Int = 500,
    val taskStallTimeoutSec: Int = 180,
    val autoHardMirrorThursday: Boolean = true,
    val keepScreenOn: Boolean = true,
    val updateManifestUrl: String = "",
    val updateMirrorPrefix: String = "",
)

data class TeamConfig(
    val id: String = UUID.randomUUID().toString(),
    val enabled: Boolean = true,
    val teamNumber: Int = 1,
    val remark: String = "主力编队",
    val archetype: String = "燃烧",
    val sinnersOrder: List<Int> = listOf(1, 2, 3, 4, 5, 6, 7),
    val starlightBonuses: List<Int> = List(10) { 0 },
    val useStarlight: Boolean = false,
    /** 开局饰品体系覆盖；空字符串 = 跟随队伍体系（由 C++ 端 opening_items_system=-1 表示）。 */
    val startingGiftArchetype: String = "",
    val startingGiftOrder: List<Int> = listOf(1, 2, 3),
    val observeEgoGift: Boolean = true,
    val shopHeal: Boolean = true,
    val shopBuy: Boolean = true,
    val shopFusion: Boolean = true,
    val shopSell: Boolean = true,
    val shopEnhance: Boolean = true,
    val aggressiveFusionOnly: Boolean = false,
    val keepArchetypeGifts: Boolean = true,
    val maxKeywordRefresh: Int = 1,
    val maxNormalRefresh: Int = 1,
    val ignoredShopFloors: List<Int> = emptyList(),
    val skillReplaceEnabled: Boolean = true,
    val skillReplaceMode: String = "1→3",
    val discardGiftArchetypes: List<String> = emptyList(),
    val avoidSkill3: Boolean = false,
    val defenseFirstRound: Boolean = false,
    val reselectTeamEveryFloor: Boolean = false,
    val normalToHardFloor: Int = 0,
    val teamCode: String = "",
) {
    companion object {
        fun defaultTeam(number: Int = 1): TeamConfig = TeamConfig(
            teamNumber = number,
            remark = if (number == 1) "主力编队" else "编队 #$number",
        )
    }
}

data class ThemePackEntry(
    val id: String,
    val nameCn: String,
    val nameEn: String,
    val isHard: Boolean,
    val defaultWeight: Int = 0,
)

object AalcCatalog {
    val SINNERS = listOf(
        1 to "李箱",
        2 to "浮士德",
        3 to "堂吉诃德",
        4 to "良秀",
        5 to "默尔索",
        6 to "鸿璐",
        7 to "希斯克利夫",
        8 to "以实玛利",
        9 to "罗佳",
        10 to "辛克莱",
        11 to "奥提斯",
        12 to "格里高尔",
    )

    val ARCHETYPES = listOf(
        "燃烧", "流血", "震颤", "破裂", "呼吸", "沉沦", "充能", "斩击", "穿刺", "打击",
    )

    val SKILL_REPLACE_MODES = listOf("1→3", "2→3", "1→2", "全换3")

    val STARLIGHT_BONUS_NAMES = listOf(
        "起始之星",
        "层积星云",
        "星际旅行",
        "倾落的流星雨",
        "双星商店",
        "卫星商店",
        "星云的宠爱",
        "星芒的引导",
        "偶然的彗星",
        "全面的可能性",
    )

    val STARLIGHT_BONUS_COSTS = listOf(10, 10, 20, 20, 30, 30, 40, 40, 50, 60)

    val STARLIGHT_BONUS_TIPS = listOf(
        "初始经费+150/+250、主题包+1、商店饰品+1、免费普刷1/2次",
        "过层经费+10%/20%/30%、卖饰品+50%/75%/100%",
        "主题包+1、刷新+2/3/4次、未记录包全员+3级、图鉴≥45拼点威力+1/2",
        "初始经费+400/500/700、初始饰品可选+1、星芒卡经费+75/150",
        "商店饰品+1、战后经费+20%/30%/40%、进店按饰品等级和获经费",
        "免费定向刷新1/2次、1层随机1级饰品1/2/3件、特殊商店+10%/25%",
        "1层全员+3级、过层+1级(上限+5/+9)、6层+3级",
        "最大速度+2、拼点威力/伤害强化/守护增益",
        "商店强化与合成高阶饰品增益",
        "初始高阶饰品与综合能力加成",
    )

    val FALLBACK_THEME_PACKS = listOf(
        ThemePackEntry("outcast", "被放逐者", "The Outcast", isHard = false),
        ThemePackEntry("unloving", "无爱者", "The Unloving", isHard = false),
        ThemePackEntry("unconfrontable", "不可直视", "The Unconfrontable", isHard = false),
        ThemePackEntry("hell_chicken", "地狱鸡", "Hell's Chicken", isHard = false),
        ThemePackEntry("sea_of_miracles", "奇迹之海", "S.E.A.", isHard = false),
        ThemePackEntry("miracle_district", "20区奇迹", "Miracle in District 20", isHard = false),
        ThemePackEntry("yield_my_flesh", "肉斩骨断", "Yield My Flesh to Claim Their Bones", isHard = false),
        ThemePackEntry("timekilling_time", "时间杀人时间", "Timekilling Time", isHard = false),
        ThemePackEntry("murder_warp", "WARP列车杀人事件", "Murder on the WARP Express", isHard = false),
        ThemePackEntry("factory_automaton", "自动化工厂", "Automated Factory", isHard = false),
        ThemePackEntry("pierce_and_bleed", "血雾弥漫", "Bloody Mist", isHard = false),
        ThemePackEntry("burn_embers", "余烬与烈焰", "Embers & Blaze", isHard = false),
        ThemePackEntry("tremor_resonance", "震颤共鸣", "Tremor Resonance", isHard = false),
        ThemePackEntry("rupture_collapse", "破裂坍缩", "Rupture Collapse", isHard = false),
        ThemePackEntry("poise_breath", "明镜止水", "Nebulizer & Poise", isHard = false),
        ThemePackEntry("sinking_deluge", "沉沦洪流", "Sinking Deluge", isHard = false),
        ThemePackEntry("charge_overload", "充能过载", "Charge Overload", isHard = false),
        ThemePackEntry("regular_checkup", "定期体检", "LCB Regular Check-up", isHard = true),
        ThemePackEntry("nocturnal_sweeping", "深夜清扫", "Nocturnal Sweeping", isHard = true),
        ThemePackEntry("la_manchaland", "拉曼恰乐园", "La Manchaland", isHard = true),
        ThemePackEntry("violet_noon", "紫罗兰的正午", "Noon of Violet", isHard = true),
        ThemePackEntry("walpurgisnacht", "瓦尔普吉斯之夜", "Walpurgisnacht", isHard = true),
        ThemePackEntry("abyssal_ego", "深渊E.G.O", "Abyssal E.G.O", isHard = true),
        ThemePackEntry("railroad_echo", "轨道回响", "Refraction Echo", isHard = true),
    )
}

object AalcTaskCatalog {
    const val TASK_ENKEPHALIN = "daily_enkephalin"
    const val TASK_ENKEPHALIN_DRY = "daily_enkephalin_dry"
    const val TASK_EXP = "daily_exp"
    const val TASK_THREAD = "daily_thread"
    const val TASK_REWARDS = "daily_rewards"
    const val TASK_MIRROR = "mirror_dungeon"
    const val TASK_OBSERVE = "observe"
    const val TASK_AUTO = "auto"

    fun checkedTaskIds(config: AalcConfig): List<String> = buildList {
        if (!config.skipEnkephalin) add(TASK_ENKEPHALIN)
        if (config.expEnabled && config.expCount > 0) add(TASK_EXP)
        if (config.threadEnabled && config.threadCount > 0) add(TASK_THREAD)
        if (config.getReward) add(TASK_REWARDS)
        if (config.mirror) add(TASK_MIRROR)
    }

    fun batchTaskId(config: AalcConfig): String? {
        val ids = checkedTaskIds(config)
        return if (ids.isEmpty()) null else "batch:${ids.joinToString(",")}"
    }

    fun displayName(taskId: String?): String = when {
        taskId == null -> "未知任务"
        taskId == TASK_ENKEPHALIN -> "体力换模块"
        taskId == TASK_ENKEPHALIN_DRY -> "体力换模块 (Dry)"
        taskId == TASK_EXP -> "经验采光本"
        taskId == TASK_THREAD -> "纺锤采光本"
        taskId == TASK_REWARDS -> "领取奖励"
        taskId == TASK_MIRROR -> "自动镜牢"
        taskId == TASK_OBSERVE -> "视觉观测"
        taskId == TASK_AUTO -> "自动闭环"
        taskId.startsWith("batch:") -> "一键勾选任务"
        else -> taskId
    }
}
