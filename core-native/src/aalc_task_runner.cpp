// AALC-Android — independent executable task pipelines (see
// aalc/aalc_task_runner.hpp).
//
// Design notes that matter for maintenance:
//
//  * One `step()` per captured frame, exactly one decision per call. The engine
//    never sleeps: the settle time an action needs is expressed as the cooldown
//    the *next* call has to wait out (TapGate), so a fast frame cadence simply
//    turns into "wait" decisions instead of extra taps.
//  * Every pipeline is a small staged FSM (a stage cursor per task) with the
//    shared guard/combat layers checked first. That is deliberately different
//    from upstream AALC's "match anything, react" loops: the loop that tapped
//    the enkephalin module forever on the live phone was a reaction list without
//    a latch, so here every "did it already happen" flag is explicit.
//  * Anchors are resolved through `AnchorEngine::matchBestVariant`, so `default`
//    theme wins over `dark` and `crop` entries (no ROI) are searched full-frame.

#include "aalc/aalc_task_runner.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "aalc/json_lite.hpp"
#include "aalc/mirror_shop.hpp"
#include "aalc/vision.hpp"

namespace aalc {
namespace {

/// Tap duration used for every injected tap (upstream AALC's 60 ms).
constexpr int kTapDurationMs = 60;
/// Swipe duration for the mirror shop / theme pack drag fallbacks.
constexpr int kSwipeDurationMs = 600;
/// `mirror/theme_pack/theme_pack_features` sprite size (the manifest's
/// `sprite_size`). Upstream's multi-target search reports the *match centre*, so
/// the runner reconstructs it from `match_x/match_y` even when the sprite file
/// itself is missing from a phone's asset bundle.
constexpr int kThemePackSpriteW = 31;
constexpr int kThemePackSpriteH = 32;
/// `base/leave_up_confirm_assets` settle time.
constexpr int kLeaveUpSettleMs = 400;
/// Upstream `click_title_screen_safely()` waits >= 5 s between title taps.
constexpr int kTitleScreenSettleMs = 5000;
/// One `backToLobby()` step (back / back2 / modal dismiss).
constexpr int kLobbyStepSettleMs = 800;
/// Escalation thresholds for `escalatedWindow()`: fast clam first, then the
/// wider windows only after the frame really had nothing for us.
constexpr int kIdleTicksClam = 6;
constexpr int kIdleTicksNormal = 14;
/// `backToLobby()`'s "tap a blank corner" point (upstream `mouse_click_blank`).
constexpr int kBlankCornerX = 12;
constexpr int kBlankCornerY = 12;

/// `get_floor.py`'s floor-progress band, in 2560x1440 base coordinates
/// (x, y, w, h). The runner scales it by `frame.height / 1440`.
constexpr int kFloorBandX = 760;
constexpr int kFloorBandY = 495;
constexpr int kFloorBandW = 1100;
constexpr int kFloorBandH = 95;
/// Upstream `FLOOR_CLEAR_MIN_AREA` (300 px at 1440p) and the 80 px centroid
/// separation, both scaled by `h / 1440`.
constexpr float kFloorMinAreaBase = 300.0f;
constexpr float kFloorMinDistBase = 80.0f;

/// Upstream `get_prize.py::PASS_DOT_MIN_AREA` / `min_dist=80` at the 1440p
/// baseline: a pass-mission tab badge is a >= 500 px dark-red blob and two
/// badges are never closer than 80 px.
constexpr int kPassDotMinAreaBase = 500;
constexpr int kPassDotMinDistBase = 80;
/// Pass mission sweep bounds. Upstream claims once per tab per dot, so five
/// coin taps per tab is already generous; the sweep cap is a hard stop for a
/// frame that keeps re-reporting the same status coins.
constexpr int kPassCoinTapBudget = 5;
/// Seasonal has two card pages (upstream `_scroll_pass_missions`), so its
/// budget covers both. The tapped-spot list is shared, so a swipe that failed
/// to move the page can never re-tap the same coin.
constexpr int kPassSeasonalCoinTapBudget = 10;
/// 3 tabs x (1 select + up to 10 seasonal-page coins) + the seasonal swipe.
constexpr int kPassSweepTickBudget = 32;
/// How often a missing tab sprite may be waited for before the sweep skips the
/// tab (a tab that is not rendered cannot be selected, and claiming its coins
/// on the previous tab's page is exactly the live-phone double-claim bug).
constexpr int kPassTabOpenMissBudget = 2;
/// The reward track is opened with at most three probes, then the stage moves
/// on regardless (a persistent `battle_pass_assets` must never stall the run).
constexpr int kBattlePassProbeBudget = 3;
/// Empty reward-track checks before `daily_rewards` walks back to the lobby.
constexpr int kPassClaimCheckBudget = 3;
/// Frames the gift popup may stay open without a card / Select signal before
/// the acquire-gift rung releases the frame to the event handler.
constexpr int kAcquireGiftWaitBudget = 2;

/// At most this many un-tapped idle ticks before the stall ladder is charged.
constexpr int kStallRecoveryLimit = 2;
/// The anti-spin guard: the same ladder anchor tapped this often inside the
/// window without a state change is treated as "no progress".
constexpr int kSameLadderTaps = 4;
constexpr int64_t kSameLadderWindowMs = 10000;

/// Event choice picking (`mirror.py::event_handling`): a locked / non-selectable
/// option card swallows every tap on its own sprite, so `select_first_option`
/// must be tapped at most this often at one location before the handler walks
/// down to the next card instead (the live-phone 13:59:57-14:00:50 loop tapped
/// `[697, 196]` 20+ times forever).
constexpr int kEventChoiceTapBudget = 2;
/// `event_handling()`'s `event_chance` escape counter (`mirror.py:1282` starts it
/// at 15): every choice pick spends one; at zero the handler stops picking cards
/// and taps the terminal buttons / Skip to force the event closed.
constexpr int kEventChanceStart = 15;
/// Frames a dead choice panel (locked option, no Skip on screen) may hold before
/// the handler releases the frame to the caller's recovery ladder.
constexpr int kEventDeadWaitBudget = 6;
/// Disabled Skip taps a dead choice panel may swallow before the handler tries
/// pressing the option row interiors instead (live 06:14 event: Skip is greyed
/// out while a choice is required and swallowed 85 taps over 3 minutes).
constexpr int kEventDeadSkipBudget = 3;
/// Interior-centre fallback presses on a dead choice panel: both the matched
/// row and the next stacked row (the matcher often only sees the first bracket).
constexpr int kEventDeadCenterBudget = 6;
/// `event/select_first_option_assets` is only the ~26px left bracket of an
/// option row ~480px wide at 720p; tapping the bracket edge did not activate
/// the choice on the live phone, so option picks land ~230px further right.
constexpr int kEventOptionInteriorOffset = 230;
/// Vertical pitch between stacked option rows at 720p.
constexpr int kEventRowPitch = 96;
/// Longer press for the dead-panel option fallback (ms).
constexpr int kEventDeadPressMs = 120;
/// Reward / reward-card confirm retry delay (upstream `_CLAIM_RETRY_DELAY`).
constexpr int kClaimRetryDelayMs = 5000;
/// Upstream `mirror.py:586` taps `claim_rewards_confirm_assets` with
/// `threshold=0.75` (the manifest's 0.80 missed it on the live phone).
constexpr float kMirrorRewardConfirmThreshold = 0.75f;
/// `claim_rewards_assets` taps per reward visit. The button stays visible behind
/// its own confirmation popup (the dim overlay keeps the template score high),
/// so an unbounded ladder re-tapped it 20+ times in an endless loop
/// (live 12-14 00:05:31-51) and never reached the popup's confirm / enkephalin
/// button. Upstream clicks it once per loop iteration and then works the popup.
constexpr int kMirrorRewardClaimTapCap = 3;
/// `battle_finish_confirm_assets` taps per reward visit (bounded safety net: the
/// result dialog normally closes on the first tap).
constexpr int kMirrorRewardFinishTapCap = 8;
/// Unknown frames (no mirror rung matched at all) before `runMirror()` hands the
/// frame to `backToLobby()`. Two ticks used to be enough - `idle_ticks` also
/// counted cooldown waits - so every mid-combat cut-in / transition walked the
/// live run into `backToLobby()` (12-14 23:34:30-33).
constexpr int kMirrorRecoverUnknownTicks = 20;
/// After a battle frame, mirror recovery stays off for this long: the run is
/// still mid-combat/finishing even while the pause icon is hidden.
constexpr int64_t kMirrorCombatQuietMs = 20000;
/// Upstream `sleep(1.25)` after tapping a map node.
constexpr int kMirrorNodeSettleMs = 1250;
/// How many frames a tapped road may take to reveal `enter_assets` before the
/// road is considered disconnected (`search_road.py` sleeps 1.25 s and probes
/// the button; a road without a path never shows it).
constexpr int kMirrorNodeEnterWaits = 2;
/// Upstream `search_road.py:82-84` next-column road offsets from the bus anchor
/// (1440p baseline): mid `(500, 50)`, down `(500, 450)`, up `(500, -400)`.
constexpr float kMirrorRoadDx = 500.0f;
constexpr float kMirrorRoadDy[3] = {50.0f, 450.0f, -400.0f};
/// `get_node_weight` matches a node within `+-125*s` of a road slot; `+-140*s`
/// is a little more forgiving of 720p rounding and still never straddles two
/// slots (the slots are >= 200 px apart at 720p).
constexpr float kMirrorRoadMatchRadius = 140.0f;
/// Upstream `mouse_drag(..., drag_time=1.5)` / `change_times = 5`.
constexpr int kMirrorCameraDragMs = 1500;
constexpr int kMirrorCameraDragLimit = 5;
/// A camera drag that moves the bus less than this (in frame pixels) proves the
/// map did not scroll. Two such drags in a row mean the map is pinned at a
/// scroll boundary: at the Boss column the map's RIGHT edge cannot be dragged to
/// `x < 150*s` at all, so the remaining 1.5 s drags only waste time (and can
/// jitter the node the boss tap is anchored on). Stop dragging and path from
/// wherever the bus is instead.
constexpr int kMirrorBusStallPx = 20;
constexpr int kMirrorCameraEdgeStallLimit = 2;
/// A detected Boss in the ADJACENT column is tapped at its own centre rather
/// than at the fixed `bus + 500*s` road slot: at the right scroll edge the last
/// column can sit closer to / farther from the bus than 500*s, and the Boss may
/// be one row off the three fixed slots. The adjacent column is `500*s` away;
/// accept 0.6x..1.4x of that so a two-columns-away Boss is never clicked.
constexpr float kMirrorBossColumnMinScale = 0.6f;
constexpr float kMirrorBossColumnMaxScale = 1.4f;
/// `!bus.found` recovery: a 6-step multi-direction pan ladder (720p coords,
/// scaled by `fh / 720`), then bounded settle ticks before the stall watchdog
/// decides. A single direction can never pull back a bus that overshot by more
/// than one screen, and a `road up/down` tap can leave the bus clipped at the
/// top/bottom edge - so the ladder pans right twice, up, down, then left twice.
struct MirrorRecenterPan {
    int x1;
    int y1;
    int x2;
    int y2;
};
constexpr MirrorRecenterPan kMirrorBusMissPans[] = {
    {280, 360, 820, 360},  // miss 1: pan right (left-overshot bus)
    {280, 360, 820, 360},  // miss 2: pan right again (> one screen left)
    {640, 560, 640, 180},  // miss 3: pan up (bottom-clipped bus)
    {640, 180, 640, 560},  // miss 4: pan down (top-clipped bus)
    {820, 360, 280, 360},  // miss 5: pan left (right-overshot bus)
    {820, 360, 280, 360},  // miss 6: pan left again (> one screen right)
};
constexpr int kMirrorBusMissPanCount =
    sizeof(kMirrorBusMissPans) / sizeof(kMirrorBusMissPans[0]);
constexpr int kMirrorBusMissPanLimit = kMirrorBusMissPanCount;
static_assert(kMirrorBusMissPanCount == 6, "one pan per bus miss");
constexpr int kMirrorBusMissLimit = 8;
constexpr int kMirrorPanMs = 1200;
/// Upstream `battle.py` cap: 5 failed battles in a row -> restart the run.
constexpr int kBattleFailLimit = 5;
/// Reward card pick priority tables (upstream
/// `tasks/mirror/reward_card.py::reward_card_model`, models 0..3). The app's
/// `reward_cards_select` picks one; model 0 is the compiled default.
const char* const kRewardCardModel0[] = {
    "mirror/get_reward_card/gain_starlight",
    "mirror/get_reward_card/gain_ego",
    "mirror/get_reward_card/gain_cost",
    "mirror/get_reward_card/gain_cost_and_ego",
    "mirror/get_reward_card/gain_ego_resource",
};
const char* const kRewardCardModel1[] = {
    "mirror/get_reward_card/gain_starlight",
    "mirror/get_reward_card/gain_cost",
    "mirror/get_reward_card/gain_ego",
    "mirror/get_reward_card/gain_cost_and_ego",
    "mirror/get_reward_card/gain_ego_resource",
};
const char* const kRewardCardModel2[] = {
    "mirror/get_reward_card/gain_cost",
    "mirror/get_reward_card/gain_ego",
    "mirror/get_reward_card/gain_cost_and_ego",
    "mirror/get_reward_card/gain_ego_resource",
    "mirror/get_reward_card/gain_starlight",
};
const char* const kRewardCardModel3[] = {
    "mirror/get_reward_card/gain_ego",
    "mirror/get_reward_card/gain_cost",
    "mirror/get_reward_card/gain_cost_and_ego",
    "mirror/get_reward_card/gain_ego_resource",
    "mirror/get_reward_card/gain_starlight",
};
constexpr std::size_t kRewardCardModelSize = 5;

/// The priority table for `reward_cards_select` (clamped to 0..3).
const char* const* rewardCardModel(int select) {
    switch (select) {
        case 1: return kRewardCardModel1;
        case 2: return kRewardCardModel2;
        case 3: return kRewardCardModel3;
        default: return kRewardCardModel0;
    }
}

/// Manifest ids referenced by the pipelines (kept in one place so a rename in
/// the asset manifest is a one-line change).
namespace id {

const char* const kWindow = "home/window_assets";
const char* const kDrive = "home/drive_assets";
const char* const kBack = "home/back_assets";
const char* const kBack2 = "home/back2_assets";
const char* const kMail = "home/mail_assets";
const char* const kSeason = "home/season_assets";
const char* const kLuxcavation = "home/luxcavation_assets";
const char* const kMirrorDungeons = "home/mirror_dungeons_assets";
const char* const kInfernoBus = "home/inferno_bus_assets";
const char* const kEnkephalinBox = "home/enkephalin_box_assets";
const char* const kCloseAnniversaryEvent = "home/close_anniversary_event_assets";

// ---- upstream `back_init_menu.py` / `retry.py` assets ---------------------
const char* const kConnecting = "base/connecting_assets";
const char* const kWaiting = "base/waiting_assets";
const char* const kWaiting2 = "base/waiting_2_assets";
const char* const kClearAllCaches = "base/clear_all_caches_assets";
const char* const kUpdateConfirm = "base/update_confirm_assets";
const char* const kOnlyOption = "base/only_option_assets";
const char* const kRetry = "base/retry";
const char* const kRetryCountdown = "base/retry_countdown";
const char* const kTryAgain = "base/try_again";

const char* const kStorySkipConfirm = "scenes/story_skip_confirm_assets";
const char* const kStorySkip = "scenes/story_skip_assets";
const char* const kStoryMenu = "scenes/story_meun_assets";

const char* const kEnkephalinCancel = "enkephalin/enkephalin_cancel_assets";
const char* const kEnkephalinConfirm = "enkephalin/enkephalin_confirm_assets";
const char* const kEnkephalinAllIn = "enkephalin/all_in_assets";
const char* const kEnkephalinUseLunacy = "enkephalin/use_lunacy_assets";

const char* const kMailClaimAll = "mail/claim_all_assets";
const char* const kMailClose = "mail/close_assets";
const char* const kMailPrizeConfirm = "mail/get_mail_prize_confirm";

const char* const kExpEnter = "luxcavation/exp_enter";
const char* const kThreadTab = "luxcavation/thread_assets";
const char* const kThreadEnter = "luxcavation/thread_enter_assets";
const char* const kThreadEnterUp80 = "luxcavation/thread_enter_up80_assets";
const char* const kThreadConsume = "luxcavation/thread_consume";
const char* const kThreadScrollBar = "luxcavation/thread_scroll_bar";

const char* const kTeamIdentify = "teams/identify_assets";
const char* const kTeamClearSelection = "teams/clear_selection_confirm_assets";
const char* const kToBattleNormal = "battle/normal_to_battle_assets";
const char* const kToBattleChain = "battle/chaim_to_battle_assets";

const char* const kPassMissions = "pass/pass_missions_assets";
const char* const kPassCoins = "pass/pass_coin";
const char* const kPassBattlePass = "pass/battle_pass_assets";
const char* const kPassClaimAll = "pass/claim_all_assets";
const char* const kPassDaily = "pass/daily_assets";
const char* const kPassDaily2 = "pass/daily2_assets";
const char* const kPassWeekly = "pass/weekly_assets";
const char* const kPassWeekly2 = "pass/weekly2_assets";
const char* const kPassSeasonal = "pass/seasonal_assets";
const char* const kPassSeasonal2 = "pass/seasonal2_assets";

const char* const kLeaveUp = "base/leave_up_assets";
const char* const kLeaveUpConfirm = "base/leave_up_confirm_assets";

const char* const kCombatPause = "battle/pause_assets";
const char* const kCombatWinRate = "battle/win_rate_assets";
const char* const kCombatMoreInfo = "battle/more_information_assets";
const char* const kCombatTurn = "battle/turn_assets";
const char* const kCombatWinRateCard = "battle/win_rate_card";
const char* const kCombatGearRight = "battle/gear_right";
const char* const kCombatInMirror = "battle/in_mirror_assets";
/// The in-battle unit-status / card carousel toggle. Upstream
/// `battle.py:270-273` closes that panel by clicking an offset from this
/// anchor; it must never be confused with `base/leave_up_assets`.
const char* const kBattleViewStatus = "battle/view_status_assets";
const char* const kCombatFinishConfirm = "battle/battle_finish_confirm_assets";
const char* const kCombatContinue = "battle/continue_assets";
const char* const kCombatDeadAll = "battle/dead_all";
const char* const kCombatDeadAllConfirm = "battle/dead_all_confirm_assets";
const char* const kCombatGiveUp = "battle/give_up_assets";
const char* const kCombatNormalGiveUp = "battle/normal_give_up_assets";
const char* const kCombatSetting = "battle/setting_assets";
const char* const kClearRewardsExp1 = "battle/clear_rewards_EXP_1_assets";
const char* const kClearRewardsExp2 = "battle/clear_rewards_EXP_2_assets";
const char* const kClearRewardsExp3 = "battle/clear_rewards_EXP_3_assets";
const char* const kClearRewardsThread = "battle/clear_rewards_thread_assets";

const char* const kMirrorLegend = "mirror/road_in_mir/legend_assets";
const char* const kMirrorEnter = "mirror/road_in_mir/enter_assets";
const char* const kMirrorNodeEvent = "mirror/road_in_mir/event";
const char* const kMirrorNodeShop = "mirror/road_in_mir/shop";
const char* const kMirrorNodeBattle = "mirror/road_in_mir/battle";
const char* const kMirrorNodeFocused = "mirror/road_in_mir/focused_encounter";
const char* const kMirrorNodeRisky = "mirror/road_in_mir/risky_encounter";
/// The floor Boss. `best.onnx` reports it as `boss_battle` (class #1); this
/// crop is only a fallback when the bundle ships a `boss_battle` sprite, but it
/// is also the seam the host tests use to inject a Boss node (the model is not
/// available without ORT).
const char* const kMirrorNodeBoss = "mirror/road_in_mir/boss_battle";
/// The road-stripe crops (`up` / `mid` / `down`). Upstream never taps these to
/// walk the map (they are the road art the touch path crosses), and neither does
/// the runner; they are kept listed so a regression that reintroduces them is a
/// one-line diff.
[[maybe_unused]] const char* const kMirrorNodeUp = "mirror/road_in_mir/up";
[[maybe_unused]] const char* const kMirrorNodeDown = "mirror/road_in_mir/down";
[[maybe_unused]] const char* const kMirrorNodeMid = "mirror/road_in_mir/mid";

const char* const kMirrorThemePack = "mirror/theme_pack/feature_theme_pack_assets";
const char* const kMirrorThemePackNormal = "mirror/theme_pack/normal_assets";
const char* const kMirrorThemePackHard = "mirror/theme_pack/hard_assets";
const char* const kMirrorThemePackRefresh = "mirror/theme_pack/refresh_assets";
/// The floor selector. It is listed here only so `handleMirrorThemePack` can
/// assert it never taps it (a tap there opens the floor menu and stalls the
/// run); the pipeline never uses the id otherwise.
[[maybe_unused]] const char* const kMirrorThemePackSetting =
    "mirror/theme_pack/theme_pack_setting_assets";
const char* const kMirrorThemePackFeatures = "mirror/theme_pack/theme_pack_features";

const char* const kMirrorRewardStats =
    "mirror/claim_reward/battle_statistics_assets";
const char* const kMirrorRewardClaim = "mirror/claim_reward/claim_rewards_assets";
const char* const kMirrorRewardClaimConfirm =
    "mirror/claim_reward/claim_rewards_confirm_assets";
const char* const kMirrorRewardForfeit = "mirror/claim_reward/claim_forfeit_assets";
const char* const kMirrorRewardAcquired =
    "mirror/claim_reward/rewards_acquired_assets";
const char* const kMirrorRewardClear = "mirror/claim_reward/clear_assets";
const char* const kMirrorRewardComplete =
    "mirror/claim_reward/complete_mirror_100%_assets";
const char* const kMirrorRewardUseEnkephalin =
    "mirror/claim_reward/use_enkephalin_assets";
const char* const kMirrorWeeklyBonuses = "mirror/claim_reward/weekly_bonuses";
const char* const kMirrorInfinityClose = "mirror/infinity_mirror_close_assets";

const char* const kMirrorTeamStars = "mirror/road_to_mir/select_team_stars_assets";
const char* const kMirrorTeamConfirm = "mirror/road_to_mir/select_team_confirm_assets";
const char* const kMirrorStarCoins = "mirror/road_to_mir/dreaming_star/coins_assets";
const char* const kMirrorStarConvert =
    "mirror/road_to_mir/dreaming_star/convert_star_to_cost_assets";
const char* const kMirrorStarNoConvert =
    "mirror/road_to_mir/dreaming_star/no_convert_star_to_cost_assets";
const char* const kMirrorStarLevelOne =
    "mirror/road_to_mir/dreaming_star/level_one_bonus_assets";
const char* const kMirrorStarLevelTwo =
    "mirror/road_to_mir/dreaming_star/level_two_bonus_assets";
const char* const kMirrorStarConfirm =
    "mirror/road_to_mir/dreaming_star/select_star_confirm_assets";
const char* const kMirrorStarEnter =
    "mirror/road_to_mir/dreaming_star/dreaming_star_enter_assets";
const char* const kMirrorStarAll = "mirror/road_to_mir/select_all_stars_assets";
const char* const kMirrorGiftSearchOn =
    "mirror/road_to_mir/activate_gift_search_on_assets";
const char* const kMirrorGiftSearchOff =
    "mirror/road_to_mir/activate_gift_search_off_assets";
const char* const kMirrorGiftSlashScroll = "mirror/road_to_mir/slash_gift_1";
const char* const kMirrorGiftBluntAnchor = "mirror/road_to_mir/blunt_gift_1_assets";
const char* const kMirrorObserveReject =
    "mirror/road_to_mir/observe_ego_gift/reject_gift_bbox";
const char* const kMirrorGiftConfirm =
    "mirror/road_to_mir/select_init_ego_gifts_confirm_assets";
const char* const kMirrorQuickStart = "mirror/road_to_mir/quick_start_assets";
const char* const kMirrorLevelConfirm = "mirror/road_to_mir/level_confirm_assets";
const char* const kMirrorEnterMirror = "mirror/road_to_mir/enter_mirror_assets";
const char* const kMirrorEnterMirrorConfirm = "mirror/road_to_mir/enter_mirror_confirm";
const char* const kMirrorEnterAssets = "mirror/road_to_mir/enter_assets";
const char* const kMirrorResume = "mirror/road_to_mir/resume_assets";
const char* const kMirrorFailedConfirm = "mirror/road_in_mir/mirror_failed_confirm_assets";

const char* const kMirrorAcquireGift = "mirror/road_in_mir/acquire_ego_gift_card";
const char* const kMirrorAcquireGiftSelect =
    "mirror/road_in_mir/acquire_ego_gift_select_assets";
const char* const kMirrorAcquireGiftBox =
    "mirror/road_in_mir/acquire_ego_gift_box_assets";
const char* const kMirrorGiftGetConfirm =
    "mirror/road_in_mir/ego_gift_get_confirm_assets";
const char* const kMirrorRefuseGift = "mirror/road_in_mir/refuse_gift_assets";
const char* const kMirrorRefuseGiftConfirm =
    "mirror/road_in_mir/refuse_gift_confirm_assets";
const char* const kMirrorEncounterReward =
    "mirror/road_in_mir/select_encounter_reward_card_assets";
const char* const kMirrorRewardCardConfirm =
    "mirror/get_reward_card/get_reward_card_confirm_assets";
const char* const kMirrorContinueChoosing =
    "mirror/get_reward_card/continue_choosing_assets";
const char* const kMirrorEgoGiftGetBbox = "mirror/road_in_mir/ego_gift_get_bbox";

const char* const kMirrorShopLeave = "mirror/shop/leave_assets";
const char* const kMirrorShopLeaveConfirm = "mirror/shop/leave_shop_confirm_assets";
/// Shop-panel identifiers the reward/guard layers use to prove a shop modal is
/// covering the frame (so `"返回"` / reward art can never hijack it).
const char* const kMirrorShopPowerUp = "mirror/shop/power_up_assets";
const char* const kMirrorShopSort = "mirror/shop/sort_button_assets";
/// The infinity-mirror notice plate (a reward-page predicate together with
/// `infinity_mirror_close_assets`).
const char* const kMirrorInfinity = "mirror/infinity_mirror_assets";
/// "No sinners selected" markers on the battle/team screens.
const char* const kTeamNoneSinner = "teams/none_sinner_assets";
const char* const kBattleSelectNone = "battle/select_none_assets";

const char* const kEventSkip = "event/skip_assets";
const char* const kEventChoices = "event/choices_assets";
const char* const kEventSelectToGainEgo = "event/select_to_gain_ego";
const char* const kEventFirstOption = "event/select_first_option_assets";
const char* const kEventContinue = "event/continue_assets";
const char* const kEventProceed = "event/proceed_assets";
const char* const kEventCommence = "event/commence_assets";
const char* const kEventCommenceBattle = "event/commence_battle_assets";
const char* const kEventEffectButton = "mirror/road_in_mir/event_effect_button";
const char* const kEventEffectConfirm = "mirror/road_in_mir/select_event_effect_confirm";
const char* const kEventPerformCheck = "event/perform_the_check_feature_assets";
const char* const kEventUnknown = "event/unknown_event";
const char* const kEventAdvantageCheck = "event/advantage_check";
const char* const kEventGainEgoOnResult = "event/gain_a_ego_depending_on_result";
const char* const kEventAllSinnerBbox = "event/all_sinner_bbox";
const char* const kEventVeryHigh = "event/very_high";
const char* const kEventHigh = "event/high";
const char* const kEventNormal = "event/normal";
const char* const kEventLow = "event/low";
const char* const kEventVeryLow = "event/very_low";

/// `mirror/mybus_default_distance` — the bus sprite that anchors the mirror map.
const char* const kMirrorMyBus = "mirror/mybus_default_distance";

/// Luxcavation continuous-combat controls (upstream `luxcavation.py`).
const char* const kContinuousCombatUp =
    "luxcavation/continuous_combat_up_box";
const char* const kThreadContinuousCombatShow =
    "luxcavation/thread_continuous_combat_show_box";

/// Enkephalin -> Lunacy refresh ladder (`make_enkephalin_module.py`).
const char* const kEnkephalinLunacy = "enkephalin/lunacy_assets";
const char* const kEnkephalinLunacySpend26 = "enkephalin/lunacy_spend_26_assets";
const char* const kEnkephalinLunacySpend52 = "enkephalin/lunacy_spend_52_assets";
const char* const kEnkephalinLunacySpend78 = "enkephalin/lunacy_spend_78_assets";

const char* const kMirrorToWindow = "mirror/road_in_mir/to_window_assets";
const char* const kMirrorToWindowConfirm =
    "mirror/road_in_mir/towindow&forfeit_confirm_assets";
/// `mirror/road_in_mir/clear_floor` — the "finish this floor" plate. Upstream
/// only ever *ends a run* through the reward page, never by tapping this; it is
/// listed so a regression is visible.
[[maybe_unused]] const char* const kMirrorClearFloor =
    "mirror/road_in_mir/clear_floor";
const char* const kMirrorExitSetting = "mirror/road_in_mir/setting_assets";

}  // namespace id

/// The enkephalin ladder's needs are owned by EnkephalinStateMachine + the
/// anchor engine's observation builder; see `TaskRunner::Impl::runEnkephalin`.

}  // namespace

// ---------------------------------------------------------------------------
// TaskStep JSON
// ---------------------------------------------------------------------------

std::string TaskStep::toJson() const {
    std::string json = "{";
    json += jsonlite::member("ok", jsonlite::boolean(outcome != TaskOutcome::Failed)) +
            ",";
    json += jsonlite::member("engine", jsonlite::quote("aalc_task_runner")) + ",";
    json += jsonlite::member("outcome", jsonlite::quote(taskOutcomeName(outcome))) +
            ",";
    json += jsonlite::member("task", jsonlite::quote(task)) + ",";
    json += jsonlite::member("state", jsonlite::quote(state)) + ",";
    json += jsonlite::member("action", jsonlite::quote(action)) + ",";
    json += jsonlite::member("anchor", jsonlite::quote(anchor)) + ",";
    json += jsonlite::member("matched", jsonlite::boolean(matched)) + ",";
    json += jsonlite::member("tapped", jsonlite::boolean(tapped)) + ",";
    json += jsonlite::member("tap", "[" + std::to_string(x) + "," + std::to_string(y) + "]") +
            ",";
    json += jsonlite::member("swipe",
                             "[" + std::to_string(x) + "," + std::to_string(y) +
                                 "," + std::to_string(x2) + "," +
                                 std::to_string(y2) + "]") +
            ",";
    json += jsonlite::member("swipe_duration_ms",
                             std::to_string(swipe_duration_ms)) +
            ",";
    json += jsonlite::member("key_code", std::to_string(key_code)) + ",";
    json += jsonlite::member("wait_ms", std::to_string(wait_ms)) + ",";
    json += jsonlite::member("cooldown_remaining_ms",
                             std::to_string(cooldown_remaining_ms)) +
            ",";
    json += jsonlite::member("batch_index", std::to_string(batch_index)) + ",";
    json += jsonlite::member("batch_size", std::to_string(batch_size)) + ",";
    json += jsonlite::member("message", jsonlite::quote(message)) + ",";
    json += jsonlite::member("error", jsonlite::quote(error));
    json += "}";
    return json;
}

std::string taskStepJson(const TaskStep& step) { return step.toJson(); }

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct TaskRunner::Impl {
    Impl(AnchorEngine& anchors_ref, IDeviceBridge& bridge_ref, IEventSink* sink_ref)
        : anchors(anchors_ref), bridge(bridge_ref), sink(sink_ref) {}

    AnchorEngine& anchors;
    IDeviceBridge& bridge;
    IEventSink* sink;
    OcrEngine* ocr = nullptr;
    const TaskAnchorSource* anchor_source = nullptr;
    std::function<int64_t()> clock;
    std::mutex mutex;

    TaskConfig config;
    std::vector<std::string> queue;
    int index = 0;
    std::string task;
    std::string state = "IDLE";
    std::string last_message;
    bool running = false;
    TapGate gate{kDefaultTapCooldownMs};
    int64_t started_ms = 0;
    int64_t last_progress_ms = 0;

    // per-task progress
    int stage = 0;
    int completed = 0;        ///< exp/thread battles or mirror runs finished
    int key_stage = 0;        ///< AutoCombatHelper P -> Enter sequencing
    int map_key_stage = 0;    ///< Mirror map DPAD_UP -> enter sequencing
    int scroll_tries = 0;     ///< thread stage-list scroll retries
    int theme_pack_tries = 0; ///< mirror theme pack refresh retries
    int lobby_tries = 0;      ///< back-to-lobby retries
    /// Frames in a row that produced no match at all. Drives `escalatedWindow()`
    /// so a slightly drifted UI element can never stall a pipeline forever.
    int idle_ticks = 0;
    /// Alternates the last-resort blank-corner tap and KEYCODE_ESCAPE.
    int lobby_fallback_flips = 0;
    /// Rotates the three `click_title_screen_safely()` points (upstream does too).
    int title_tap_index = 0;
    bool map_page_active = false;
    bool combat_finished = false;
    bool team_selected = false;
    int team_select_step = 0;
    int team_scroll_pages_done = 0;
    /// Remaining downward swipes of the 40-row team-list reset
    /// (`_team_list_reset_swipe_count`).
    int team_reset_swipes_left = 0;

    // ---- daily rewards (`daily_rewards`) --------------------------------
    /// The mail box keeps `mail/claim_all_assets` on screen (greyed out) even
    /// when there is nothing left to claim, and its tap budget is unlimited:
    /// upstream's "tap once, then wait for the close button" is what stops the
    /// empty-mailbox tap loop.
    bool mail_claim_tapped = false;
    int mail_idle_ticks = 0;
    /// True once we tapped `home/window_assets` to ensure we are on the 1st
    /// top-level tab (`Window`), not `Drive` / `Sinners` / `Theater` / `Extract`
    /// (which all share the same bottom nav bar & top-right Mail icon!).
    bool window_tab_confirmed = false;
    /// Pass mission sweep: 0 = Daily, 1 = Weekly, 2 = Seasonal, 3 = done.
    /// The cursor only ever moves forward, so a tab is opened and claimed at
    /// most ONCE per sweep (the live-phone log claimed Daily/Weekly twice).
    int pass_tab_step = 0;
    /// 0 = tab not selected yet (probe/tap it first), 1 = selected and ready to
    /// claim. Coins are NEVER claimed while this is 0: the previous tab's page
    /// is still on screen.
    int pass_tab_probes = 0;
    /// Frames spent waiting for the current tab's sprite to render.
    int pass_tab_open_misses = 0;
    /// Anti-loop bound for the mission sweep. `pass/pass_coin` is a *status*
    /// sprite: Limbus keeps it on rows that are already claimed (or cannot be
    /// claimed yet), so "a coin is on screen" can never be the loop condition
    /// (that is the live-phone `[367, 312]` tap loop). Upstream
    /// `get_prize.py::_claim_pass_missions` claims ONCE per tab and only re-runs
    /// while the tab's badge ROI still has an unclaimed dot; here every tab gets
    /// at most `kPassCoinTapBudget` coin taps (preferring un-tapped spots), and
    /// the whole sweep is capped by `pass_sweep_ticks`.
    int pass_coin_taps_this_tab = 0;
    int pass_sweep_ticks = 0;
    /// Coin spots already tapped during the current tab (`tap_x`, `tap_y`).
    std::vector<std::pair<int, int>> pass_coins_tapped;
    /// The interactive pass screen closed itself (back to the lobby).
    bool pass_page_lost = false;
    /// How often the pass page had to be re-opened after closing itself.
    int pass_page_reopens = 0;
    bool pass_missions_opened = false;
    int pass_missions_taps = 0;
    /// Frames spent looking for the mission page before its tabs rendered.
    int pass_missions_probe_ticks = 0;
    int season_tap_count = 0;
    int season_wait_ticks = 0;
    int pass_open_wait_ticks = 0;
    bool battle_pass_opened = false;
    bool pass_claim_all_tapped = false;
    /// The `base/only_option_assets` confirm popup was already accepted once
    /// (it can stay on screen while the reward animation runs).
    bool pass_confirm_tapped = false;
    int pass_claim_checks = 0;
    int battle_pass_probes = 0;

    // ---- mirror run setup (team / starlight / initial E.G.O gift) --------
    int mirror_clean_step = 0;
    bool mirror_sinners_applied = false;
    int mirror_sinner_cursor = 0;
    bool starlight_convert_synced = false;
    bool starlight_all_tapped = false;
    bool starlight_level_tapped = false;
    int starlight_cursor = 0;
    bool starlight_plus_pending = false;
    bool starlight_enter_tapped = false;
    bool init_gift_archetype_tapped = false;
    bool init_gift_observe_synced = false;
    bool init_gift_scrolled = false;
    int init_gift_order_cursor = 0;
    int init_gift_confirm_taps = 0;
    /// How many times the row picks were replayed after Confirm stayed on
    /// screen (bounded, so a stubborn page can never tap forever).
    int init_gift_retries_used = 0;
    /// Frames the gift-system tab was not visible yet (bounded wait).
    int init_gift_tab_misses = 0;
    bool theme_pack_difficulty_checked = false;
    int theme_pack_drag_tries = 0;
    /// Consecutive frames the theme-pack refresh button was missing while its
    /// animation played (bounded: only then is refresh declared unavailable).
    int theme_pack_refresh_miss = 0;
    int unknown_theme_pack_weight = -5;
    int mirror_setup_completed = 0;
    bool reward_clear_latched = false;
    /// True once the reward page's `rewards_acquired_assets` acknowledgement
    /// was tapped (or the claim completed). The mirror run is only counted as
    /// finished when the reward page then leaves the screen - `clear_assets` is
    /// a static "CLEAR" badge, NEVER a button.
    bool reward_claimed_latched = false;
    /// `claim_rewards_confirm_assets` taps for the current reward visit, capped
    /// at 3 so the confirm can never oscillate wait/tap forever.
    int mirror_reward_confirm_taps = 0;
    /// `rewards_acquired_assets` taps for the current reward visit (bounded).
    int mirror_reward_acquired_taps = 0;
    /// `battle_finish_confirm_assets` taps for the current reward visit. The
    /// battle result dialog is the FIRST upstream reward rung
    /// (`mirror.py:581`); without it `mirror_failed_confirm_assets` stole the
    /// victory result checkmark (live 12-14 00:05:29).
    int mirror_reward_finish_taps = 0;
    /// `claim_rewards_assets` taps for the current reward visit and when the last
    /// one landed. Once the claim dialog is open the claim button stays visible
    /// behind it, so re-tapping it forever never advances the page.
    int mirror_reward_claim_taps = 0;
    int64_t mirror_reward_claim_at_ms = 0;
    /// Consecutive frames `runMirror()` could not recognise at all.
    int mirror_unknown_ticks = 0;
    /// Timestamp of the last frame that looked like a battle. Recovery (which
    /// may open settings / forfeit) is forbidden while the run is this recent.
    int64_t mirror_combat_ms = 0;
    bool theme_packs_loaded = false;
    /// True while the Mirror Hub / Resume dialog owns the frame. Entry tap
    /// budgets are re-armed once per hub visit, and the recovery ladders must
    /// never dismiss the dialog with the Drive/Window nav, a blank corner or Esc
    /// (the live-phone "enter mirror, immediately cancel" loop).
    bool mirror_entry_active = false;

    // ---- mirror run state machine (reward page / floor / map / events) ----
    /// Explicit reward-page stage (0 = claim, 1 = use-enkephalin, 2 = bonuses,
    /// 3 = confirm, 4 = acquired). `mirror_reward_retry_at_ms` throttles a
    /// claim-confirm that stayed on screen past its 5 s retry delay.
    int mirror_reward_stage = 0;
    int64_t mirror_reward_retry_at_ms = 0;
    /// `get_floor.py`: `mirror_floor` is `regions + 1` (0 = unknown) and
    /// `floor_detect_failed` stops repeated panel probes on the same floor.
    int mirror_floor = 0;
    bool floor_detect_failed = false;
    bool pack_page_active = false;
    int mirror_floor_setting_misses = 0;
    /// Mutable difficulty (`normal_to_hard_floor` flips it mid-run).
    bool hard_mode = false;
    bool hard_reward_eligible = false;
    int floor_detect_step = 0;
    /// Reward-card stage (0 = select a `gain_*` card, 1 = tap confirm).
    int reward_card_stage = 0;
    int reward_card_empty_waits = 0;
    int64_t reward_card_retry_at_ms = 0;
    /// Mid-run E.G.O gift pick (`mirror.py:1441-1594`).
    int acquire_gifts_picked = 0;
    int acquire_gift_select_taps = 0;
    /// A real gift popup was recognised (cards, or box + refuse): the rung may
    /// keep the frame while the Select button animates in. Without this latch a
    /// popup whose cards vanish after the pick would be released to the event
    /// handler mid-confirm.
    bool acquire_gift_page_active = false;
    /// Frames the latched popup spent without cards/Select; bounded so an
    /// Event screen can never be swallowed by "waiting for the E.G.O gift
    /// cards" (the live-phone 14-frame hijack).
    int acquire_gift_wait_ticks = 0;
    /// Event "choose the best sinner" rotating fallback index
    /// (`event_handling.py::fallback_offset`).
    int event_sinner_offset = 0;
    int64_t event_action_ms = 0;
    /// Drops every event choice-card cursor and the `event_chance` budget. Called
    /// the moment the "Choices" header (or any card) leaves the screen, so a
    /// fresh event always starts on card #1 - and when leaving the event for a
    /// battle / map / shop / reward, so a stale "dead panel" latch can never
    /// suppress the next event's choices.
    void resetEventChoiceCycle() {
        event_option_index = 0;
        event_option_taps = 0;
        event_option_steps = 0;
        event_options_dead = false;
        event_dead_wait_ticks = 0;
        event_dead_skip_taps = 0;
        event_dead_center_taps = 0;
        event_chance = kEventChanceStart;
        event_effect_pending = false;
    }

    /// The event choice-card cursor (`mirror.py::event_handling`'s escape ladder).
    /// `event_option_index` is the card row currently being picked (0 = the
    /// first card), `event_option_taps` how often that exact coordinate was
    /// already tapped without the screen advancing. Both reset the moment the
    /// choice panel goes away (`resetEventChoiceCycle()`), so a fresh event
    /// always starts on card #1.
    int event_option_index = 0;
    int event_option_taps = 0;
    /// `event_option_steps` = distinct card rows already exhausted this panel;
    /// once it reaches the card count the panel is declared non-interactive.
    int event_option_steps = 0;
    bool event_options_dead = false;
    /// Frames a dead choice panel (locked option, no Skip on screen) may hold
    /// before the handler releases the frame to the caller's recovery ladder.
    int event_dead_wait_ticks = 0;
    /// Disabled-Skip taps already spent on this dead panel, and interior-centre
    /// fallback presses already tried afterwards.
    int event_dead_skip_taps = 0;
    int event_dead_center_taps = 0;
    /// Once event_chance hits zero the handler stops picking cards and taps the
    /// terminal ladder (`skip` / `continue` / `proceed`) to force the event
    /// closed (`mirror.py:1282`).
    int event_chance = kEventChanceStart;
    /// Set for exactly one frame after `event_effect_button` was tapped so the
    /// following `select_event_effect_confirm` is accepted once, inside the
    /// event rung - and never from a generic ladder that also runs on the Shop.
    bool event_effect_pending = false;
    /// Mirror map: `best.onnx` candidates, the bus anchor and the tapped node
    /// that still needs `enter_assets` (`mirror_search_road`).
    std::vector<DetectedNode> map_nodes;
    bool map_nodes_scanned = false;
    int map_camera_drags = 0;
    bool map_tapped_pending_enter = false;
    /// Set while waiting for `enter_assets` after tapping the bus anchor itself.
    /// Upstream `search_road_from_road_map()` / `enter_next_node()` first taps
    /// `mybus_default_distance` as a shortcut (and again as a fallback after a
    /// road slot fails to reveal Enter); on the live game tapping the bus opens
    /// the node-confirm panel even when the road-slot coordinates miss.
    bool map_pending_bus_click = false;
    bool map_bus_click_tried = false;
    int map_enter_retries = 0;
    int map_dpad_direction = 0;  ///< -1 up, 0 mid, +1 down (keyboard navigation)
    /// Bitmask of the three road slots (`search_road.py`) tried since the last
    /// bus move / `enter_assets` tap: a road that does not connect must never be
    /// tapped again while another one is still open.
    int map_tried_roads_mask = 0;
    /// Road index that the pending `enter_assets` wait belongs to (-1 = none).
    int map_pending_road = -1;
    /// Last bus anchor position, so a significant move restarts the road cycle.
    int map_last_bus_x = 0;
    int map_last_bus_y = 0;
    bool map_have_bus_pos = false;
    /// Consecutive map-page ticks with no bus (bounded gentle pan recovery).
    int map_bus_misses = 0;
    /// Camera-drag boundary detection: the bus position when the last drag was
    /// issued, how many consecutive drags moved it <= `kMirrorBusStallPx`, and
    /// the latch that stops dragging once the map is pinned at a scroll edge.
    int map_drag_prev_bus_x = 0;
    int map_drag_prev_bus_y = 0;
    bool map_drag_prev_valid = false;
    int map_drag_stalls = 0;
    bool map_camera_edge = false;
    /// A detected adjacent Boss is tapped at its own centre. `map_pending_boss`
    /// marks the pending `enter_assets` wait; `map_boss_tried` stops re-tapping
    /// a Boss that did not open until the bus moves / the map is re-scanned.
    bool map_pending_boss = false;
    bool map_boss_tried = false;
    /// Battle / touch-automation latches.
    bool battle_visible_latched = false;
    bool combat_touch_only = false;
    int combat_touch_stage = 0;
    int battle_fail_times = 0;
    /// Stall recovery ladder (`TaskRunner::step`): each relaunch is charged
    /// against `stall_recoveries` so a genuinely dead screen still fails.
    int stall_recoveries = 0;
    /// Modular Mirror Dungeon shop FSM (`in_shop.py` + `assets/rules.json`).
    MirrorShopController shop_controller;
    /// Anti-spin guard: the same ladder anchor tapped this many times inside
    /// `kSameLadderWindowMs` without a state change is treated as no progress.
    std::string ladder_anchor;
    std::string ladder_state;
    int same_ladder_taps = 0;
    bool ladder_spinning = false;
    int64_t first_same_tap_ms = 0;
    /// `lunacy_refresh_count` progress (`EnkephalinDecision::Done` -> refresh).
    int lunacy_refreshes_done = 0;
    bool lunacy_refresh_started = false;
    /// Continuous combat: the batch size armed for the next battle.
    int continuous_batch_size = 1;
    int continuous_up_misses = 0;
    bool continuous_combat_armed = false;
    /// `pick_attempts` / `pick_skip` fallback after a failed EXP/Thread tap.
    int pick_attempts = 0;
    int pick_skip = 0;
    bool pass_seasonal_page2_done = false;
    /// Ordered pack preferences (best first). `weight >= 1000` marks an entry
    /// that came from the app's own weights, otherwise it is the weight from
    /// `assets/theme_pack_list.json`.
    std::vector<std::pair<std::string, int>> theme_pack_prefs;
    int preferred_thresholds = 0;
    /// `reward_cards_select` (0..3): the encounter reward-card priority table.
    /// Parsed from the app's config JSON in `startWithJson()`.
    int reward_cards_select = 0;
    /// How often one manifest id was tapped during the current task run. Some
    /// lashes (the mirror gift-search toggle, "select all stars") undo their
    /// own effect when tapped twice, which used to be a silent infinite loop.
    std::vector<std::pair<std::string, int>> tap_counts;
    EnkephalinStateMachine enkephalin;

    [[nodiscard]] int64_t nowMs() const { return clock ? clock() : steadyNowMs(); }

    // ---- plumbing ------------------------------------------------------

    [[nodiscard]] TaskStep beginStep(const std::string& action,
                                     const std::string& state_name) {
        TaskStep step;
        step.task = task;
        step.state = state_name;
        step.action = action;
        step.batch_index = index;
        step.batch_size = static_cast<int>(queue.size());
        return step;
    }

    void report(const std::string& event, const std::string& detail) {
        if (sink != nullptr) sink->onTaskProgress(event, detail);
    }

    TaskStep commit(TaskStep step) {
        const int64_t now = nowMs();
        const int settle = step.wait_ms > 0 ? step.wait_ms : config.tap_cooldown_ms;
        // The anti-spin guard is evaluated before the tap so a repeated tap of
        // one anchor in one state does not count as progress (see below).
        const bool spinning = ladderSpinning(step);
        // A map-node tap proves nothing on its own: the road may be
        // disconnected, so only a confirmed tap (`enter_assets`) or an actual
        // battle/event/shop screen is progress. Refreshing the clock here
        // starved the stall watchdog on the live phone.
        const bool progress_tap = step.anchor != "mirror_node";

        if (step.action == "tap") {
            if (config.dry_run) {
                step.message += " (dry run: tap planned only)";
            } else {
                step.tapped = bridge.tap(step.x, step.y, kTapDurationMs);
                if (!step.tapped) step.message += " (tap rejected by the bridge)";
            }
            gate.noteTap(now, settle);
            if (!spinning && progress_tap) last_progress_ms = now;
        } else if (step.action == "key") {
            if (config.dry_run) {
                step.message += " (dry run: key planned only)";
            } else {
                step.tapped = bridge.keyEvent(step.key_code);
                if (!step.tapped) {
                    step.message += " (key injection unavailable)";
                }
            }
            gate.noteTap(now, settle);
            if (!spinning && progress_tap) last_progress_ms = now;
        } else if (step.action == "swipe") {
            if (config.dry_run) {
                step.message += " (dry run: swipe planned only)";
            } else {
                step.tapped = bridge.swipe(step.x, step.y, step.x2, step.y2,
                                           step.swipe_duration_ms > 0
                                               ? step.swipe_duration_ms
                                               : kSwipeDurationMs);
                if (!step.tapped) step.message += " (swipe rejected by the bridge)";
            }
            gate.noteTap(now, settle);
            last_progress_ms = now;
        } else if (step.action == "wait") {
            gate.hold(now, step.wait_ms > 0 ? step.wait_ms : 300);
        }

        if (!step.message.empty() && sink != nullptr) {
            sink->onLog(step.action == "error" ? LogLevel::Warn : LogLevel::Info,
                        "task", task + "/" + step.state + ": " + step.message);
        }
        last_message = step.message;
        if (!step.state.empty() && step.state != state) {
            state = step.state;
            // A state change is progress: the watchdog must only fire when the
            // engine is stuck on *one* screen, not while a screen loads slowly.
            last_progress_ms = now;
        }
        step.cooldown_remaining_ms = gate.remainingMs(now);
        noteLadderTap(step);
        return step;
    }

    /// True when `step` repeats one ladder anchor too often inside the window
    /// without a state change. The tap still lands (some screens need it), but
    /// it must not refresh `last_progress_ms`, so the stall ladder - and not an
    /// endless tap loop - decides what happens next.
    [[nodiscard]] bool ladderSpinning(const TaskStep& step) const {
        if (step.action != "tap" && step.action != "key") return false;
        if (step.anchor.empty()) return false;
        if (step.anchor != ladder_anchor || step.state != ladder_state) return false;
        return ladder_spinning;
    }

    /// Tracks `(anchor, state)` taps. The first `kSameLadderTaps` taps inside
    /// `kSameLadderWindowMs` count as progress; the next identical tap latches
    /// `ladder_spinning`, so every further tap of the same anchor in the same
    /// state stops refreshing `last_progress_ms`. The latch clears the moment a
    /// different anchor or a different state appears.
    void noteLadderTap(const TaskStep& step) {
        if (step.action != "tap" && step.action != "key") return;
        const int64_t now = nowMs();
        if (step.anchor.empty()) {
            same_ladder_taps = 0;
            ladder_spinning = false;
            return;
        }
        if (step.anchor != ladder_anchor || step.state != ladder_state) {
            ladder_anchor = step.anchor;
            ladder_state = step.state;
            same_ladder_taps = 1;
            first_same_tap_ms = now;
            ladder_spinning = false;
            return;
        }
        ++same_ladder_taps;
        if (!ladder_spinning && same_ladder_taps > kSameLadderTaps &&
            now - first_same_tap_ms <= kSameLadderWindowMs) {
            ladder_spinning = true;
        }
    }

    TaskStep waitStep(const std::string& state_name, int delay_ms,
                      const std::string& message) {
        TaskStep step = beginStep("wait", state_name);
        step.wait_ms = delay_ms;
        step.message = message;
        return commit(step);
    }

    TaskStep tapStep(const std::string& state_name, const std::string& anchor_id,
                     int x, int y, int settle_ms, const std::string& message) {
        TaskStep step = beginStep("tap", state_name);
        step.anchor = anchor_id;
        step.x = x;
        step.y = y;
        step.wait_ms = settle_ms;
        step.matched = true;
        step.message = message;
        return commit(step);
    }

    TaskStep keyStep(const std::string& state_name, int key_code, int settle_ms,
                     const std::string& message) {
        TaskStep step = beginStep("key", state_name);
        step.key_code = key_code;
        step.wait_ms = settle_ms;
        step.message = message;
        return commit(step);
    }

    TaskStep swipeStep(const std::string& state_name, int x1, int y1, int x2,
                       int y2, int settle_ms, const std::string& message,
                       int gesture_ms = 0) {
        TaskStep step = beginStep("swipe", state_name);
        step.x = x1;
        step.y = y1;
        step.x2 = x2;
        step.y2 = y2;
        step.wait_ms = settle_ms;
        step.swipe_duration_ms = gesture_ms;
        step.matched = true;
        step.message = message;
        return commit(step);
    }

    TaskStep doneStep(const std::string& message) {
        TaskStep step = beginStep("done", "DONE");
        step.outcome = TaskOutcome::Done;
        step.message = message;
        return step;
    }

    TaskStep failedStep(const std::string& message) {
        TaskStep step = beginStep("error", "FAILED");
        step.outcome = TaskOutcome::Failed;
        step.error = message;
        step.message = message;
        return step;
    }

    // ---- matching ------------------------------------------------------

    struct Hit {
        bool found = false;
        AnchorMatch match;
        AnchorDef anchor;
        [[nodiscard]] float score() const { return match.score; }
    };

    /// Current search window: start narrow and fast (upstream AALC's `clam`
    /// model), widen to `normal` after 6 unmatched frames, then search the whole
    /// frame after 14. A slightly drifted button therefore never stalls a task.
    [[nodiscard]] SearchWindow escalatedWindow() const {
        if (idle_ticks < kIdleTicksClam) return SearchWindow::Clam;
        if (idle_ticks < kIdleTicksNormal) return SearchWindow::Normal;
        return SearchWindow::Aggressive;
    }

    Hit probe(const FrameView& frame, const char* id_id,
              SearchWindow window = SearchWindow::Clam, float threshold = 0.0f,
              float high_confidence = 0.90f) {
        Hit hit;
        if (anchor_source != nullptr) {
            // `window` is only forwarded when the caller asked explicitly;
            // otherwise the seam keeps its `match()` contract.
            hit.match = window == SearchWindow::Clam
                            ? anchor_source->match(id_id)
                            : anchor_source->matchInWindow(id_id, window);
            hit.anchor.id = id_id;
            hit.anchor.kind = "anchor";
            hit.anchor.threshold = threshold > 0.0f ? threshold : 0.80f;
            hit.found = hit.match.error.empty() && hit.match.matched;
            return hit;
        }
        AnchorDef anchor;
        hit.match = anchors.matchBestVariant(frame, id_id, AnchorEngine::preferredLocales(),
                                            window, threshold, &anchor, high_confidence);
        hit.anchor = anchor;
        hit.found = hit.match.error.empty() && hit.match.matched;
        return hit;
    }

    /// `probe()` with the auto-escalating window: use this for every anchor that
    /// a pipeline needs to *get somewhere* (lobby recovery, stage probes).
    Hit find(const FrameView& frame, const char* id_id, float threshold = 0.0f) {
        return probe(frame, id_id, escalatedWindow(), threshold);
    }

    /// `find()` that never searches narrower than `SearchWindow::Normal`: for the
    /// mirror cards / shop that historically needed the wider window, but that
    /// must still widen to the whole frame once nothing matched for a while.
    Hit findWide(const FrameView& frame, const char* id_id, float threshold = 0.0f) {
        const SearchWindow window = escalatedWindow() == SearchWindow::Clam
                                        ? SearchWindow::Normal
                                        : escalatedWindow();
        return probe(frame, id_id, window, threshold);
    }

    std::vector<AnchorMatch> matchAll(const FrameView& frame, const char* id_id,
                                      int min_dist_px = 40) {
        if (anchor_source != nullptr) return anchor_source->matchAll(id_id);
        AnchorDef anchor;
        std::string error;
        return anchors.matchMultiTargets(frame, id_id, AnchorEngine::preferredLocales(),
                                         0.0f, min_dist_px, &anchor, &error);
    }

    struct LadderEntry {
        const char* id_id;
        int settle_ms;
    };

    /// Maximum number of taps one id may receive per task run. Toggle anchors
    /// must never be tapped twice (the second tap flips them back).
    static int tapBudgetFor(const std::string& anchor_id) {
        static const char* const once[] = {
            id::kMirrorStarAll, id::kMirrorGiftSearchOn, id::kMirrorGiftSearchOff,
            id::kMirrorTeamStars,     id::kMirrorStarCoins,
            id::kMirrorStarConfirm,
            // The empty mailbox keeps this button on screen (greyed out); a
            // second tap is never useful, only a tap loop.
            id::kMailClaimAll,        id::kMirrorStarEnter,
        };
        for (const char* entry : once) {
            if (anchor_id == entry) return 1;
        }
        static const char* const twice[] = {
            id::kPassClaimAll,
            // The gift Select button stays on screen while the popup closes; a
            // swallowed tap must be allowed to retry (upstream loops it), and
            // `mirror_reward_stage` / `reward_clear_latched` are the real guards.
            id::kMirrorAcquireGiftSelect, id::kMirrorAcquireGiftBox,
            id::kMirrorRewardClear,
        };
        for (const char* entry : twice) {
            if (anchor_id == entry) return 2;
        }
        // Upstream `road_to_mir` re-clicks `enter_assets` / `enter_mirror_assets`
        // on EVERY loop iteration (`continue`) for up to 30 attempts - they are
        // not toggles. A budget of 2 was spent on the first run, so a later
        // re-entry skipped the Resume/Enter popup, fell through to the Drive nav
        // and closed the hub again (the live-phone "enter mirror, immediately
        // cancel" loop). `handleMirrorEntry` also re-arms these per hub visit.
        if (anchor_id == id::kMirrorEnterMirror ||
            anchor_id == id::kMirrorEnterAssets ||
            anchor_id == id::kMirrorQuickStart) {
            return 30;
        }
        if (anchor_id == id::kMirrorTeamConfirm ||
            anchor_id == id::kMirrorGiftConfirm) {
            return 6;
        }
        // `base/retry` literally reads "返回"/"Return" and is present on many
        // ordinary screens; give it a small bounded budget (and it is only ever
        // tapped with a disconnect companion signal, see `handleGuards()`).
        if (anchor_id == id::kRetry) {
            return 3;
        }
        // `base/leave_up_assets` is a generic white triangle. It false-matched
        // the unit-info carousel's pager arrow while a battle was running and,
        // because its default budget is unlimited, looped until manual BACK
        // (live 12-21 09:03-09:12). It is now result-screen-only AND bounded.
        if (anchor_id == id::kLeaveUp || anchor_id == id::kLeaveUpConfirm ||
            anchor_id == id::kBattleViewStatus) {
            return 6;
        }
        // Ordinary buttons are not toggles: effectively unlimited (the daily
        // pipelines repeat them `set_EXP_count` / `set_thread_count` times).
        return 1000;
    }

    [[nodiscard]] int tapsOf(const std::string& anchor_id) const {
        for (const auto& entry : tap_counts) {
            if (entry.first == anchor_id) return entry.second;
        }
        return 0;
    }

    void noteTapOf(const std::string& anchor_id) {
        for (auto& entry : tap_counts) {
            if (entry.first == anchor_id) {
                ++entry.second;
                return;
            }
        }
        tap_counts.emplace_back(anchor_id, 1);
    }

    /// Forgets every tap recorded for one id, so a fresh hub visit gets a fresh
    /// entry budget (the tap_count lives for the whole task run otherwise).
    void resetTapCount(const std::string& anchor_id) {
        tap_counts.erase(
            std::remove_if(tap_counts.begin(), tap_counts.end(),
                           [&anchor_id](const std::pair<std::string, int>& entry) {
                               return entry.first == anchor_id;
                           }),
            tap_counts.end());
    }

    /// Taps the first matching anchor of a priority ladder that still has
    /// budget left.
    bool tapLadder(const FrameView& frame, const LadderEntry* entries,
                   std::size_t count, const std::string& state_name,
                   TaskStep& step) {
        for (std::size_t i = 0; i < count; ++i) {
            Hit hit = find(frame, entries[i].id_id);
            if (!hit.found) continue;
            if (tapsOf(entries[i].id_id) >= tapBudgetFor(entries[i].id_id)) {
                continue;
            }
            noteTapOf(entries[i].id_id);
            step = tapStep(state_name, entries[i].id_id, hit.match.tap_x,
                           hit.match.tap_y, entries[i].settle_ms,
                           std::string("tap ") + entries[i].id_id);
            return true;
        }
        return false;
    }

    // ---- shared layers -------------------------------------------------

    /// Top-level shell check: Limbus Company shows the same bottom nav bar
    /// (`window`, `drive`, `enkephalin_box`) and top-right `mail` icon across
    /// ALL top-level tabs (`Window`, `Sinners`, `Drive`, `Dispenser`, `Extract`,
    /// `Theater`). We reject `Drive`-only content (`luxcavation`,
    /// `mirror_dungeons`, `inferno_bus`), and pipelines that specifically need
    /// the 1st tab (`Window`, where the Season Pass banner lives) tap
    /// `home/window_assets` once just like upstream `back_init_menu.py:42`.
    bool atLobby(const FrameView& frame) {
        if (probe(frame, id::kLuxcavation, SearchWindow::Normal).found ||
            probe(frame, id::kMirrorDungeons, SearchWindow::Normal).found ||
            probe(frame, id::kInfernoBus, SearchWindow::Normal).found) {
            return false;
        }
        const bool has_window = probe(frame, id::kWindow, SearchWindow::Normal).found;
        const bool has_drive = probe(frame, id::kDrive, SearchWindow::Normal).found;
        const bool has_mail = probe(frame, id::kMail, SearchWindow::Normal).found;
        if (has_window && (has_drive || has_mail)) return true;
        if (has_drive && has_mail) return true;
        if (has_drive &&
            probe(frame, id::kEnkephalinBox, SearchWindow::Normal).found) {
            return true;
        }
        return false;
    }

    /// True when a Mirror Dungeon shop page or one of its modals (keyword
    /// refresh / enhance / fuse / skill replace) owns the frame. The shared
    /// guard layers consult this so `base/retry` ("返回"/"Return") and the
    /// reward-page crops can never hijack a shop dialog.
    [[nodiscard]] bool shopDialogVisible(const FrameView& frame) {
        if (task != "mirror_dungeon") return false;
        return shop_controller.visitActive() ||
               shop_controller.dialogVisible(frame, activeMirrorTeam(), anchors,
                                             anchor_source);
    }

    /// Upstream `retry.click_title_screen_safely()`: rotate the three safe
    /// landing points and never touch the account / clear-cache buttons.
    TaskStep tapTitleScreenSafely(const FrameView& frame,
                                  const std::string& state_name) {
        const int w = frame.width > 0 ? frame.width : 1280;
        const int h = frame.height > 0 ? frame.height : 720;
        static const float kPoints[3][2] = {
            {0.86f, 0.80f}, {0.74f, 0.83f}, {0.91f, 0.58f}};
        const int point = title_tap_index % 3;
        ++title_tap_index;
        const int x = std::clamp(
            static_cast<int>(std::lround(static_cast<float>(w) * kPoints[point][0])),
            1, w - 1);
        const int y = std::clamp(
            static_cast<int>(std::lround(static_cast<float>(h) * kPoints[point][1])),
            1, h - 1);
        return tapStep(state_name, id::kClearAllCaches, x, y, kTitleScreenSettleMs,
                       "click the title screen safely (point " +
                           std::to_string(point + 1) + ")");
    }

    /// "Are we inside at least one battle screen?" - used by the mid-scene
    /// entry so a task started while a battle runs resumes combat handling
    /// instead of first fighting its way back to the lobby. The mirror-only
    /// screens (`in_mirror`, `turn`, `dead_all`, `win_rate_card`) are included
    /// because a Mirror Dungeon battle frequently shows no pause icon.
    bool battleScreenVisible(const FrameView& frame) {
        // The pause icon is a small HUD sprite: strictly Clam (an escalating
        // search false-matches ordinary screens).
        if (probe(frame, id::kCombatPause, SearchWindow::Clam).found) return true;
        static const char* const battle_ids[] = {
            id::kCombatWinRate,    id::kCombatMoreInfo,
            id::kCombatFinishConfirm, id::kCombatInMirror, id::kCombatTurn,
            id::kCombatDeadAll};
        for (const char* battle_id : battle_ids) {
            if (find(frame, battle_id).found) return true;
        }
        // `battle/win_rate_card` is a 14x74 full-frame `crop` that false-matches
        // the Theme Pack / map art. Alone it must NEVER mean "in battle": the
        // touch-fallback pair is `win_rate_card` + `gear_right` (upstream
        // `battle.py:184-187`).
        return probe(frame, id::kCombatWinRateCard, SearchWindow::Clam).found &&
               probe(frame, id::kCombatGearRight, SearchWindow::Clam).found;
    }

    /// "Is the Team Formation screen already open?"
    bool teamScreenVisible(const FrameView& frame) {
        return find(frame, id::kTeamIdentify).found ||
               find(frame, id::kToBattleNormal).found;
    }

    /// 1:1 port of upstream `tasks/base/back_init_menu.py`.
    ///
    /// One decision per call, in upstream's priority order: proven lobby ->
    /// direct window jump -> title screen -> mirror exit -> story skip -> open
    /// modals -> back buttons -> in-battle escape -> blank-corner tap / Esc.
    /// `lobby_tries` bounds the recovery so a screen with *nothing* recognisable
    /// reports a failure (`backToLobby` returns false after 30 tries) instead of
    /// tapping a blank corner forever.
    TaskStep backToLobby(const FrameView& frame, const std::string& state_name) {
        if (++lobby_tries > 30) {
            return failedStep("back to lobby: gave up after 30 recovery ticks");
        }
        const SearchWindow window = escalatedWindow();

        // -- loading: never tap during a transition -----------------------
        // Strictly Clam (upstream `retry()`'s default model): these HUD-corner
        // sprites are 36-189 px wide and false-match ordinary screens under
        // Normal/Aggressive, which is what locked the live phone in a
        // "back to lobby: waiting (base/waiting_assets)" loop.
        static const char* const wait_ids[] = {id::kConnecting, id::kWaiting,
                                              id::kWaiting2};
        for (const char* wait_id : wait_ids) {
            if (!probe(frame, wait_id, SearchWindow::Clam).found) continue;
            TaskStep step = waitStep(state_name, 500,
                                     std::string("back to lobby: waiting (") +
                                         wait_id + ")");
            step.anchor = wait_id;
            step.matched = true;
            return step;
        }

        // -- 0a: the Mirror Hub / Resume dialog must be accepted, never closed -
        // On the hub the bottom-nav `window` / `drive` buttons are still on
        // screen under the dialog, and both the "direct window jump" below and
        // the blank-corner / Esc last resort CLOSE the Resume popup. That was
        // the live-phone loop: enter the mirror -> recovery taps the nav -> the
        // popup is cancelled -> try to enter again. Resume / enter instead.
        if (task == "mirror_dungeon" && mirrorEntrySurfaceVisible(frame)) {
            static const LadderEntry hub_ladder[] = {
                {id::kMirrorResume, 1200},
                {id::kMirrorEnterMirror, 1200},
                {id::kMirrorEnterAssets, 1200},
            };
            TaskStep picked;
            if (tapLadder(frame, hub_ladder,
                          sizeof(hub_ladder) / sizeof(hub_ladder[0]), state_name,
                          picked)) {
                return picked;
            }
            TaskStep hub_wait =
                waitStep(state_name, 500,
                         "mirror hub: waiting for the resume/enter button");
            hub_wait.matched = true;
            return hub_wait;
        }

        // -- 0b: reconnect (upstream `retry()` runs at the top of the loop) --
        // `base/retry` is literally the text "返回"/"Return": it is tapped ONLY
        // with a real disconnect companion signal (`retry_countdown` /
        // `try_again` / `connecting`), at upstream's stricter 0.90 bar, and
        // NEVER while a shop modal owns the frame. `base/try_again` is a signal
        // only (upstream `retry.py` never clicks it as a standalone button).
        if (!shopDialogVisible(frame)) {
            Hit countdown = probe(frame, id::kRetryCountdown, SearchWindow::Clam);
            if (countdown.found) {
                noteTapOf(id::kRetryCountdown);
                return tapStep(state_name, id::kRetryCountdown,
                               countdown.match.tap_x, countdown.match.tap_y, 2500,
                               "reconnect: wait out the retry countdown");
            }
            Hit retry = probe(frame, id::kRetry, SearchWindow::Clam, 0.90f);
            if (retry.found &&
                tapsOf(id::kRetry) < tapBudgetFor(id::kRetry)) {
                const bool companion =
                    probe(frame, id::kTryAgain, SearchWindow::Clam, 0.85f).found ||
                    probe(frame, id::kConnecting, SearchWindow::Clam).found;
                if (companion) {
                    noteTapOf(id::kRetry);
                    return tapStep(state_name, id::kRetry, retry.match.tap_x,
                                   retry.match.tap_y, 900,
                                   "reconnect: retry the disconnected battle");
                }
            }
        }

        // -- 1: lobby proven ----------------------------------------------
        if (atLobby(frame)) {
            TaskStep step = waitStep(state_name, 150, "back to lobby: already there");
            step.anchor = id::kWindow;
            step.matched = true;
            return step;
        }

        // -- 2: direct jump home (drive / luxcavation / sinners / theatre /
        //       mirror hub all keep the window button on screen) ----------
        Hit window_hit = probe(frame, id::kWindow, window);
        if (window_hit.found) {
            return tapStep(state_name, id::kWindow, window_hit.match.tap_x,
                           window_hit.match.tap_y, kLobbyStepSettleMs,
                           "back to lobby (direct window jump)");
        }

        // -- 3: title screen / login --------------------------------------
        // Upstream `back_init_menu.py:113` ALWAYS forces `model="clam"` for
        // `base/clear_all_caches_assets` (a tiny 6x39 px vertical strip at the
        // bottom-left of the title screen). Probing it with Normal/Aggressive
        // causes false positives on ordinary in-game screens once `idle_ticks`
        // escalates.
        Hit title = probe(frame, id::kClearAllCaches, SearchWindow::Clam, 0.0f, 0.85f);
        if (title.found) {
            Hit update = probe(frame, id::kUpdateConfirm, window);
            if (update.found) {
                return tapStep(state_name, id::kUpdateConfirm, update.match.tap_x,
                               update.match.tap_y, 1500,
                               "title screen: confirm the game update");
            }
            return tapTitleScreenSafely(frame, state_name);
        }

        // -- 4: leaving a Mirror Dungeon run back to the lobby ------------
        Hit forfeit = probe(frame, id::kMirrorToWindowConfirm, window);
        if (forfeit.found) {
            return tapStep(state_name, id::kMirrorToWindowConfirm,
                           forfeit.match.tap_x, forfeit.match.tap_y,
                           kLobbyStepSettleMs, "mirror: confirm forfeit to window");
        }
        Hit to_window = probe(frame, id::kMirrorToWindow, window, 0.75f);
        if (to_window.found) {
            return tapStep(state_name, id::kMirrorToWindow, to_window.match.tap_x,
                           to_window.match.tap_y, kLobbyStepSettleMs,
                           "mirror: return to window");
        }
        if (probe(frame, id::kMirrorLegend, window).found) {
            Hit setting = probe(frame, id::kMirrorExitSetting, window);
            if (setting.found) {
                return tapStep(state_name, id::kMirrorExitSetting,
                               setting.match.tap_x, setting.match.tap_y,
                               kLobbyStepSettleMs, "mirror: open the map settings");
            }
        }

        // -- 5: story / cutscene ------------------------------------------
        static const LadderEntry story_ladder[] = {
            {id::kStorySkipConfirm, kLobbyStepSettleMs},
            {id::kStorySkip, kLobbyStepSettleMs},
            {id::kStoryMenu, kLobbyStepSettleMs},
        };
        TaskStep picked;
        if (tapLadder(frame, story_ladder,
                      sizeof(story_ladder) / sizeof(story_ladder[0]), state_name,
                      picked)) {
            return picked;
        }

        // -- 6: open modals / dialogs / sub-panels ------------------------
        // `base/only_option_assets` is a 52x61 generic confirm button. It is
        // probed strictly Clam (upstream `retry()`'s model): under
        // Normal/Aggressive it false-matches ordinary screens and the recovery
        // would tap a random centre button.
        Hit only_option = probe(frame, id::kOnlyOption, SearchWindow::Clam);
        if (only_option.found) {
            return tapStep(state_name, id::kOnlyOption,
                           only_option.match.tap_x, only_option.match.tap_y,
                           kLobbyStepSettleMs, "back to lobby (dismiss the dialog)");
        }
        static const LadderEntry modal_ladder[] = {
            {id::kEnkephalinCancel, kLobbyStepSettleMs},
            {id::kMailClose, kLobbyStepSettleMs},
            {id::kCloseAnniversaryEvent, kLobbyStepSettleMs},
            {id::kMirrorShopLeaveConfirm, kLobbyStepSettleMs},
            {id::kMirrorShopLeave, kLobbyStepSettleMs},
            {id::kMirrorInfinityClose, kLobbyStepSettleMs},
            {id::kMirrorGiftGetConfirm, kLobbyStepSettleMs},
            {id::kLeaveUpConfirm, kLobbyStepSettleMs},
            {id::kCombatFinishConfirm, kLobbyStepSettleMs},
            {id::kCombatContinue, kLobbyStepSettleMs},
        };
        if (tapLadder(frame, modal_ladder,
                      sizeof(modal_ladder) / sizeof(modal_ladder[0]), state_name,
                      picked)) {
            return picked;
        }

        // -- 7: back buttons (top-left) -----------------------------------
        Hit back = probe(frame, id::kBack, window);
        if (back.found) {
            return tapStep(state_name, id::kBack, back.match.tap_x,
                           back.match.tap_y, kLobbyStepSettleMs,
                           "back to lobby (back button)");
        }
        Hit back2 = probe(frame, id::kBack2, window);
        if (back2.found) {
            return tapStep(state_name, id::kBack2, back2.match.tap_x,
                           back2.match.tap_y, kLobbyStepSettleMs,
                           "back to lobby (back2 button)");
        }

        // -- 8: in-battle escape (abandoned battle) -----------------------
        // `give_up` is only offered when the user did not ask to fight to the
        // last man (a mirror run would otherwise forfeit itself), and MUST stay
        // `SearchWindow::Clam` because `normal_give_up_assets` is a small ~30x32
        // center-screen icon that easily false-matches under Normal/Aggressive.
        //
        // A mirror run is special: `back_init_menu.py:102-106` opens
        // `battle/setting_assets` and then forfeits, which is *wrong* mid-run.
        // The mirror map's own top-right gear sits at the same coordinates as
        // `battle/setting_assets` (1232,45 vs 1235,41), so the probe matched the
        // map page itself; the pause menu then opened and the runner stalled on
        // COMBAT_KEY_P/ENTER until the user intervened (live 12-14 23:34:33-51).
        // In a mirror run recovery may only RESUME an accidentally opened
        // pause/settings overlay - never open it, never give up.
        if (task == "mirror_dungeon") {
            // Resume an accidentally opened pause / settings overlay. Both the
            // pause icon and the resume button are HUD-corner art: strictly Clam.
            Hit resume = probe(frame, id::kCombatContinue, SearchWindow::Clam);
            if (resume.found) {
                return tapStep(state_name, id::kCombatContinue,
                               resume.match.tap_x, resume.match.tap_y, 900,
                               "back to lobby: resume the paused battle");
            }
            // `give_up` only exists inside the pause overlay (upstream
            // `back_init_menu.py:102-106` opens settings and then taps it). It
            // is a dismissal signal here, NEVER a tap target: tapping it would
            // forfeit the whole mirror run.
            if (probe(frame, id::kCombatGiveUp, SearchWindow::Clam).found ||
                probe(frame, id::kCombatNormalGiveUp, SearchWindow::Clam).found) {
                return tapStep(state_name, "blank_corner", kBlankCornerX,
                               kBlankCornerY, kLobbyStepSettleMs,
                               "back to lobby: close the battle settings");
            }
            // Still inside a live battle (pause icon only): never tap blind
            // here - handleCombat() owns the P/Enter / touch ladder.
            if (battleScreenVisible(frame)) {
                TaskStep wait = waitStep(
                    state_name, 1200,
                    "mirror recovery: battle in progress; waiting");
                wait.anchor = id::kCombatPause;
                wait.matched = true;
                return wait;
            }
        } else {
            if (!config.fight_to_last_man) {
                Hit normal_give_up =
                    probe(frame, id::kCombatNormalGiveUp, SearchWindow::Clam);
                if (normal_give_up.found) {
                    return tapStep(state_name, id::kCombatNormalGiveUp,
                                   normal_give_up.match.tap_x,
                                   normal_give_up.match.tap_y, 900,
                                   "back to lobby (normal give up)");
                }
                Hit give_up = probe(frame, id::kCombatGiveUp, SearchWindow::Clam);
                if (give_up.found) {
                    return tapStep(state_name, id::kCombatGiveUp,
                                   give_up.match.tap_x, give_up.match.tap_y, 900,
                                   "back to lobby (give up)");
                }
            }
            Hit battle_setting = probe(frame, id::kCombatSetting, SearchWindow::Clam);
            if (battle_setting.found) {
                return tapStep(state_name, id::kCombatSetting,
                               battle_setting.match.tap_x,
                               battle_setting.match.tap_y, 900,
                               "back to lobby (open the battle settings)");
            }
        }

        // -- 9: last resort: alternate a blank-corner tap and Esc, so both
        //       "tap outside the modal" and "Esc closes the panel" recover.
        if (lobby_fallback_flips % 2 == 0) {
            ++lobby_fallback_flips;
            const int w = frame.width > 0 ? frame.width : 1280;
            const int h = frame.height > 0 ? frame.height : 720;
            return tapStep(state_name, "blank_corner",
                           std::min(kBlankCornerX, w - 1),
                           std::min(kBlankCornerY, h - 1), kLobbyStepSettleMs,
                           "back to lobby (tap a blank corner)");
        }
        ++lobby_fallback_flips;
        return keyStep(state_name, keys::kEscape, kLobbyStepSettleMs,
                       "back to lobby (KEYCODE_ESCAPE)");
    }

    /// Global exception guard: wait on connecting screens, re-enter the game if a
    /// disconnect dropped us on the title screen, and clear the recoverable
    /// dialogs. Runs before every pipeline stage.
    bool handleGuards(const FrameView& frame, TaskStep& step) {
        const SearchWindow window = escalatedWindow();
        // Loading/waiting sprites are TINY HUD-corner art (`waiting_assets` is
        // 49x22 px at 720p, `waiting_2_assets` 36x27, `connecting_assets`
        // 189x44). Upstream `retry()` probes them with `model="clam"`; under
        // Normal/Aggressive they false-match ordinary screens and locked the
        // live phone in GLOBAL_GUARD (12:26:15). ALWAYS Clam here.
        static const char* const wait_guards[] = {id::kConnecting, id::kWaiting,
                                                 id::kWaiting2};
        for (const char* wait_id : wait_guards) {
            Hit hit = probe(frame, wait_id, SearchWindow::Clam);
            if (!hit.found) continue;
            step = waitStep("GLOBAL_GUARD", 500,
                            std::string("guard: waiting (") + wait_id + ")");
            step.anchor = wait_id;
            step.matched = true;
            return true;
        }

        // Title screen mid-task (a Shizuku/disconnect dropped the game): the
        // guard must re-enter the game by itself, never stall the task.
        // Strictly `SearchWindow::Clam` (matching upstream `back_init_menu.py:113`):
        // `base/clear_all_caches_assets` is a 6x39 px strip that false-matches
        // on Luxcavation / lobby screens if searched with Normal/Aggressive.
        Hit title = probe(frame, id::kClearAllCaches, SearchWindow::Clam, 0.0f, 0.85f);
        if (title.found) {
            Hit update = probe(frame, id::kUpdateConfirm, window);
            if (update.found) {
                step = tapStep("GLOBAL_GUARD", id::kUpdateConfirm,
                               update.match.tap_x, update.match.tap_y, 1500,
                               "guard: title screen, confirm the update");
                return true;
            }
            step = tapTitleScreenSafely(frame, "GLOBAL_GUARD");
            return true;
        }

        // A shop modal (keyword refresh / enhance / fuse / skill replace) owns
        // the frame: the reconnect ladder would tap `"返回"` (`base/retry`) and
        // destroy the shop sub-state, so skip the whole clear-guard ladder.
        if (!shopDialogVisible(frame)) {
            // `base/retry_countdown` (upstream waits 5 s, then clicks it): the
            // server is still counting down, so give it a long settle.
            Hit countdown = probe(frame, id::kRetryCountdown, SearchWindow::Clam);
            if (countdown.found &&
                tapsOf(id::kRetryCountdown) < tapBudgetFor(id::kRetryCountdown)) {
                noteTapOf(id::kRetryCountdown);
                step = tapStep("GLOBAL_GUARD", id::kRetryCountdown,
                               countdown.match.tap_x, countdown.match.tap_y, 2500,
                               "guard: wait out the retry countdown");
                return true;
            }

            // `base/retry` = "返回"/"Return": upstream `retry.py:224/246` only
            // treats it as a button at `threshold=0.90` and only beside a real
            // disconnect signal. `base/try_again` is a signal, never a tap.
            Hit retry = probe(frame, id::kRetry, SearchWindow::Clam, 0.90f);
            if (retry.found && tapsOf(id::kRetry) < tapBudgetFor(id::kRetry)) {
                const bool companion =
                    probe(frame, id::kRetryCountdown, SearchWindow::Clam).found ||
                    probe(frame, id::kTryAgain, SearchWindow::Clam, 0.85f).found ||
                    probe(frame, id::kConnecting, SearchWindow::Clam).found;
                if (companion) {
                    noteTapOf(id::kRetry);
                    step = tapStep("GLOBAL_GUARD", id::kRetry,
                                   retry.match.tap_x, retry.match.tap_y, 900,
                                   "guard: retry the disconnected battle");
                    return true;
                }
            }

            // Upstream `retry()` probes every one of these with `model="clam"`;
            // `only_option` and the update/renew plates are small dialogs that
            // must not be found full-frame.
            // A generic `only_option` confirm can be part of the Mirror Hub's
            // Resume dialog; dismissing it here would cancel the resume. Leave
            // that dialog to `handleMirrorEntry()` / `backToLobby()`.
            const bool mirror_surface =
                task == "mirror_dungeon" && mirrorEntrySurfaceVisible(frame);
            static const struct {
                const char* id_id;
                int settle_ms;
            } clear_guards[] = {
                {"base/update_close_assets", 500},
                {"base/renew_confirm_assets", 500},
                {id::kOnlyOption, 500},
            };
            for (const auto& guard : clear_guards) {
                if (mirror_surface &&
                    std::string(guard.id_id) == id::kOnlyOption) {
                    continue;
                }
                const Hit hit = probe(frame, guard.id_id, SearchWindow::Clam);
                if (!hit.found) continue;
                if (tapsOf(guard.id_id) >= tapBudgetFor(guard.id_id)) continue;
                noteTapOf(guard.id_id);
                step = tapStep("GLOBAL_GUARD", guard.id_id, hit.match.tap_x,
                               hit.match.tap_y, guard.settle_ms,
                               std::string("tap ") + guard.id_id);
                return true;
            }
        }

        // Maintenance notice: upstream's `notification_close_assets` must NOT be
        // tapped away on sight - a maintenance window would be dismissed and the
        // pipeline would spin on a dead screen. Enter a dedicated recoverable
        // wait so the stall ladder's relaunch (or the server coming back) is the
        // only thing that clears it.
        // `base/notification_close_assets` is a 190x60 plate; Clam keeps it from
        // false-matching ordinary dialogs once the window escalates.
        Hit maintenance =
            probe(frame, "base/notification_close_assets", SearchWindow::Clam);
        if (maintenance.found) {
            step = waitStep("MAINTENANCE", 5000,
                            "maintenance notice visible; waiting for the server");
            step.anchor = "base/notification_close_assets";
            step.matched = true;
            // Fail the frame loudly-but-recoverably so the daemon can surface it
            // without ever injecting a tap during maintenance.
            step.message += " (recoverable: do not dismiss)";
            return true;
        }
        return false;
    }

    /// `AutoCombatHelper`: pause, the P/Enter win-rate hotkeys (with the touch
    /// fallbacks `battle/win_rate_card` + `battle/gear_right`), dead/give-up
    /// dialogs, the finish confirm, the reward screens and the leave-up flow.
    ///
    /// Returns true when the frame was consumed. `combat_finished` is set when
    /// the battle result was confirmed.
    bool handleCombat(const FrameView& frame, TaskStep& step) {
        // `continue_assets` sits ABOVE the finish confirm so an accidental pause
        // clears before the result dialog is acknowledged. Strictly Clam: the
        // old escalating `tapLadder` let `base/leave_up_assets` (white triangle)
        // false-match the carousel pager arrow under Normal/Aggressive and loop
        // forever (live 12-21 09:03-09:12). Leave-up is handled ONLY after the
        // battle-result / statistics furniture is visible, like upstream
        // `battle.py:494-498`.
        Hit cont = probe(frame, id::kCombatContinue, SearchWindow::Clam);
        if (cont.found) {
            step = tapStep("COMBAT", id::kCombatContinue,
                           cont.match.tap_x, cont.match.tap_y, 700,
                           "resume the paused battle");
            return true;
        }

        // In-battle unit-status panel (the one with the ◀ ▶ unit carousel).
        // Upstream clicks an offset from `battle/view_status_assets` to dismiss
        // it; leaving it open made every combat control invisible to the
        // runner. Clam-only so a stray triangle full-frame can never match.
        Hit view_status = probe(frame, id::kBattleViewStatus, SearchWindow::Clam);
        if (view_status.found &&
            tapsOf(id::kBattleViewStatus) < tapBudgetFor(id::kBattleViewStatus)) {
            noteTapOf(id::kBattleViewStatus);
            const int fw = frame.width > 0 ? frame.width : 1280;
            const int fh = frame.height > 0 ? frame.height : 720;
            const float s = static_cast<float>(fh) / 1440.0f;
            const int vx = std::clamp(
                static_cast<int>(std::lround(
                    static_cast<double>(view_status.match.tap_x) + 100.0 * s)),
                10, fw - 10);
            const int vy = std::clamp(
                static_cast<int>(std::lround(
                    static_cast<double>(view_status.match.tap_y) - 500.0 * s)),
                10, fh - 10);
            step = tapStep("COMBAT_VIEW_STATUS", id::kBattleViewStatus, vx, vy, 600,
                           "close the battle unit-status view");
            return true;
        }

        // Note: `battle/normal_give_up_assets` and `battle/give_up_assets` are
        // deliberately NOT tapped in `handleCombat()`! Upstream `battle.py`
        // NEVER clicks `normal_give_up_assets` during active combat (it only
        // exists in `back_init_menu.py` after explicitly opening battle
        // settings to abandon a timed-out fight). Probing that ~30x32 icon in
        // active combat caused false forfeits in EXP Luxcavation.

        // Strictly Clam: `battle/pause_assets` is a small HUD icon that
        // false-matches a paused / non-battle screen once the window escalates;
        // an escalating `find()` parked non-battles in COMBAT_PLAYING.
        Hit pause = probe(frame, id::kCombatPause, SearchWindow::Clam);
        if (pause.found) {
            // Auto combat started: re-arm the P -> Enter sequence for the next
            // turn / battle (live 12-21 00:40: a special battle subtitle kept
            // the hotkey screen up, so key_stage stayed mid-sequence and the
            // runner spammed P/Enter every 1.5 s for minutes).
            key_stage = 0;
            step = waitStep("COMBAT_PLAYING", 1200,
                            "battle animation playing (pause icon visible); waiting");
            step.anchor = id::kCombatPause;
            step.matched = true;
            return true;
        }

        // Battle lost: upstream `battle.py:284-306`. Either three "dead" cards
        // (tap the middle one, slightly right) or the lone confirm plate at an
        // offset. Five failures in a row restart the run.
        if (handleCombatDeadAll(frame, step)) return true;

        // Win-rate / more-information / turn / mirror screens: inject P then
        // Enter (upstream AALC's hotkeys), with a touch fallback when the bridge
        // cannot inject keys (or when running dry). Once a key injection is
        // refused the runner latches `combat_touch_only` so it never sends dead
        // hardware keys again on that device.
        Hit hotkey = find(frame, id::kCombatWinRate);
        if (!hotkey.found) hotkey = find(frame, id::kCombatMoreInfo);
        if (!hotkey.found) hotkey = find(frame, id::kCombatInMirror);
        if (!hotkey.found) hotkey = find(frame, id::kCombatTurn);
        // `battle/win_rate_card` is a 14x74 full-frame `crop`. It is only a
        // battle signal together with `battle/gear_right` (upstream
        // `battle.py:184-187`); alone it false-matched the Theme Pack art and
        // injected a stray KEYCODE_P. Both probes stay strictly Clam.
        if (!hotkey.found &&
            probe(frame, id::kCombatWinRateCard, SearchWindow::Clam).found &&
            probe(frame, id::kCombatGearRight, SearchWindow::Clam).found) {
            hotkey = probe(frame, id::kCombatWinRateCard, SearchWindow::Clam);
        }
        if (hotkey.found) {
            step.anchor = hotkey.anchor.id;
            // `combat_touch_only` means the device refused keys earlier, so the
            // touch path is the only one worth trying (never re-send a dead key).
            if (!combat_touch_only && !config.dry_run) {
                if (key_stage == 0) {
                    TaskStep keyed = keyStep("COMBAT_KEY_P", keys::kP, 400,
                                             "inject KEYCODE_P (auto combat)");
                    keyed.matched = true;
                    if (keyed.tapped || config.dry_run) {
                        key_stage = 1;
                        step = keyed;
                        return true;
                    }
                    // Key injection is unavailable on this device: latch the
                    // touch-only path so live Android never loops on a dead key.
                    combat_touch_only = true;
                    combat_touch_stage = 0;
                    step = combatTouchFallback(frame, "COMBAT_TOUCH_P");
                    return true;
                }
                if (key_stage == 1) {
                    TaskStep keyed = keyStep("COMBAT_KEY_ENTER", keys::kEnter, 400,
                                             "inject KEYCODE_ENTER (auto combat)");
                    keyed.matched = true;
                    if (keyed.tapped || config.dry_run) {
                        key_stage = 2;
                        step = keyed;
                        return true;
                    }
                    key_stage = 0;
                    combat_touch_only = true;
                    combat_touch_stage = 0;
                    step = combatTouchFallback(frame, "COMBAT_TOUCH_ENTER");
                    return true;
                }
                // key_stage == 2: P + Enter were both injected, yet the very
                // next frame still shows the win-rate / turn hotkey screen
                // (auto combat never started). On the live phone a special
                // battle subtitle ("THE CURSED WOODEN DOLL HAS STOPPED MOVING…")
                // swallowed P and Enter forever: the old code alternated P and
                // Enter every 1.5 s for 6+ minutes. Do what upstream's
                // `mouse_click_rate` does: perform one touch action on the
                // win-rate control, then retry P -> Enter next frame.
                key_stage = 0;
                combat_touch_stage = 0;
                step = combatTouchFallback(frame, "COMBAT_TOUCH_RETRY");
                return true;
            }
            // Touch-only: win-rate card (nudged by +50,-50 * s) then gear_right.
            step = combatTouchFallback(frame, "COMBAT_TOUCH");
            return true;
        }

        Hit finish = find(frame, id::kCombatFinishConfirm);
        const bool result_visible =
            finish.found ||
            probe(frame, id::kMirrorRewardStats, SearchWindow::Clam).found;
        if (result_visible) {
            // Upstream `battle.py:494-498`: only here (after the finish confirm
            // / battle statistics plate is visible) are `base/leave_up_assets`
            // and its confirm dialog legal targets. Both stay Clam-only and
            // carry a tiny tap budget in `tapBudgetFor`.
            Hit leave_confirm = probe(frame, id::kLeaveUpConfirm, SearchWindow::Clam);
            if (leave_confirm.found &&
                tapsOf(id::kLeaveUpConfirm) < tapBudgetFor(id::kLeaveUpConfirm)) {
                noteTapOf(id::kLeaveUpConfirm);
                step = tapStep("COMBAT_LEAVE_UP", id::kLeaveUpConfirm,
                               leave_confirm.match.tap_x,
                               leave_confirm.match.tap_y, kLeaveUpSettleMs,
                               "confirm leaving up after the battle");
                return true;
            }
            Hit leave_up = probe(frame, id::kLeaveUp, SearchWindow::Clam);
            if (leave_up.found &&
                tapsOf(id::kLeaveUp) < tapBudgetFor(id::kLeaveUp)) {
                noteTapOf(id::kLeaveUp);
                step = tapStep("COMBAT_LEAVE_UP", id::kLeaveUp,
                               leave_up.match.tap_x, leave_up.match.tap_y,
                               kLeaveUpSettleMs,
                               "leave up from the battle result screen");
                return true;
            }
        }
        if (finish.found) {
            combat_finished = true;
            step = tapStep("BATTLE_FINISH", id::kCombatFinishConfirm,
                           finish.match.tap_x, finish.match.tap_y, 700,
                           "tap battle finish confirm");
            return true;
        }

        static const LadderEntry post_combat[] = {
            {id::kCombatContinue, 700},
            {id::kClearRewardsExp1, 700},
            {id::kClearRewardsExp2, 700},
            {id::kClearRewardsExp3, 700},
            {id::kClearRewardsThread, 700},
        };
        return tapLadder(frame, post_combat,
                         sizeof(post_combat) / sizeof(post_combat[0]), "COMBAT",
                         step);
    }

    /// Upstream `battle.py:284-306`: the "all sinners died" dialog. Three
    /// `dead_all` cards -> tap the middle one; otherwise the lone
    /// `dead_all_confirm_assets` at `(x + 200*s, y - 350*s)`. Each failure is
    /// counted; at `kBattleFailLimit` the run aborts back to the lobby.
    bool handleCombatDeadAll(const FrameView& frame, TaskStep& step) {
        if (!find(frame, id::kCombatDeadAll).found) {
            // The confirm plate alone still means the battle was lost.
            Hit confirm = find(frame, id::kCombatDeadAllConfirm);
            if (!confirm.found) return false;
            const int fh = frame.height > 0 ? frame.height : 720;
            const float s = static_cast<float>(fh) / 1440.0f;
            ++battle_fail_times;
            const int x = static_cast<int>(std::lround(
                static_cast<double>(confirm.match.tap_x) + 200.0 * s));
            const int y = static_cast<int>(std::lround(
                static_cast<double>(confirm.match.tap_y) - 350.0 * s));
            if (battle_fail_times >= kBattleFailLimit) {
                battle_fail_times = 0;
                step = backToLobby(frame, "COMBAT_RESTART");
                return true;
            }
            step = tapStep("COMBAT_DEAD_ALL", id::kCombatDeadAllConfirm, x, y, 900,
                           "battle lost; confirm the all-dead dialog");
            return true;
        }

        const std::vector<AnchorMatch> hits = matchAll(frame, id::kCombatDeadAll, 40);
        ++battle_fail_times;
        if (battle_fail_times >= kBattleFailLimit) {
            battle_fail_times = 0;
            step = backToLobby(frame, "COMBAT_RESTART");
            return true;
        }
        if (hits.size() == 3) {
            std::vector<AnchorMatch> sorted = hits;
            std::sort(sorted.begin(), sorted.end(),
                      [](const AnchorMatch& a, const AnchorMatch& b) {
                          return a.tap_y < b.tap_y;
                      });
            const AnchorMatch& middle = sorted[1];
            const int x = static_cast<int>(std::lround(
                static_cast<double>(middle.tap_x) * 1.1));
            step = tapStep("COMBAT_DEAD_ALL", id::kCombatDeadAll, x, middle.tap_y,
                           900, "battle lost; pick the middle revive card");
            return true;
        }
        Hit confirm = find(frame, id::kCombatDeadAllConfirm);
        if (confirm.found) {
            const int fh = frame.height > 0 ? frame.height : 720;
            const float s = static_cast<float>(fh) / 1440.0f;
            const int x = static_cast<int>(std::lround(
                static_cast<double>(confirm.match.tap_x) + 200.0 * s));
            const int y = static_cast<int>(std::lround(
                static_cast<double>(confirm.match.tap_y) - 350.0 * s));
            step = tapStep("COMBAT_DEAD_ALL", id::kCombatDeadAllConfirm, x, y, 900,
                           "battle lost; confirm the all-dead dialog");
            return true;
        }
        step = waitStep("COMBAT_DEAD_ALL", 600,
                        "battle lost; waiting for the revive dialog");
        return true;
    }

    /// The touch-only auto-combat path (upstream `battle.py:184-188`): tap the
    /// win-rate card nudged by `(+50*s, -50*s)`, then the right gear button.
    TaskStep combatTouchFallback(const FrameView& frame,
                                 const std::string& state_name) {
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;
        if (combat_touch_stage == 0) {
            Hit card = find(frame, id::kCombatWinRateCard, 0.75f);
            if (card.found) {
                combat_touch_stage = 1;
                const int x = static_cast<int>(std::lround(
                    static_cast<double>(card.match.tap_x) + 50.0 * s));
                const int y = static_cast<int>(std::lround(
                    static_cast<double>(card.match.tap_y) - 50.0 * s));
                return tapStep(state_name, id::kCombatWinRateCard, x, y, 500,
                               "touch fallback: win-rate card");
            }
            // Some battle overlays expose only the small win-rate emblem
            // (`battle/win_rate_assets`, tap [1004,546] on the live phone)
            // without the full card crop: tap it directly to dismiss the
            // blocking banner and let the next P+Enter sequence start combat.
            Hit rate = find(frame, id::kCombatWinRate, 0.75f);
            if (rate.found) {
                combat_touch_stage = 1;
                return tapStep(state_name, id::kCombatWinRate,
                               rate.match.tap_x, rate.match.tap_y, 500,
                               "touch fallback: win-rate emblem");
            }
        }
        Hit gear = find(frame, id::kCombatGearRight);
        if (gear.found) {
            combat_touch_stage = 0;
            return tapStep(state_name, id::kCombatGearRight, gear.match.tap_x,
                           gear.match.tap_y, 700, "touch fallback: gear right");
        }
        if (combat_touch_stage == 1) {
            // The card was tapped; give the gear button a frame to animate in.
            return waitStep(state_name, 500, "touch fallback: waiting for gear right");
        }
        return waitStep(state_name, 400, "auto combat: waiting for the next control");
    }

    /// Selects the configured team on the Team Formation screen using upstream
    /// AALC's `select_battle_team` geometry (left panel), then taps the
    /// "TO BATTLE" plate (`normal_to_battle` / `chaim_to_battle`).
    ///
    /// Note: `teams/identify_assets` (top-right ~[1200,178]@720) is a *page
    /// identifier*, NEVER a button to tap! Once `team_selected` is latched we
    /// immediately proceed to `TO_BATTLE` even though `identify_assets` stays
    /// visible on the same screen.
    ///
    /// The team number comes from the active Mirror Dungeon preset for
    /// `mirror_dungeon` and from `daily_teams` for the daily pipelines.
    bool handleToBattle(const FrameView& frame, TaskStep& step) {
        Hit normal = find(frame, id::kToBattleNormal);
        if (!normal.found) normal = find(frame, id::kToBattleChain);
        Hit identify = find(frame, id::kTeamIdentify);

        // Daily luxcavation: pick `daily_teams` in the left panel first.
        if (task != "mirror_dungeon" && identify.found && !team_selected) {
            const int team_num = std::clamp(configuredTeamNumber(), 1, 40);
            if (stepTeamList(frame, identify, team_num, step)) return true;
        }

        // Mirror Dungeon in-dungeon battle deployment (upstream `mirror.py:384`):
        // ONLY runs when `TO BATTLE` is on screen (never on the Mirror Entry
        // `select_team_stars_assets` screen, where tapping a sinner opens the
        // Identity/E.G.O loadout drawer!).
        if (task == "mirror_dungeon") {
            if (!normal.found) return false;
            // The game reset the deployment (or a fresh battle started with an
            // empty team): `none_sinner_assets` / `select_none_assets` mean the
            // previous formation is gone, so apply the preset again.
            if ((probe(frame, id::kTeamNoneSinner, SearchWindow::Clam).found ||
                 probe(frame, id::kBattleSelectNone, SearchWindow::Clam).found) &&
                (identify.found || normal.found)) {
                mirror_sinners_applied = false;
            }
            if (identify.found && !mirror_sinners_applied) {
                const MirrorTeamConfig& team = activeMirrorTeam();
                if (!team.sinners_order.empty()) {
                    if (stepSinnerFormation(frame, identify, team, step)) return true;
                    mirror_sinners_applied = true;
                }
            }
        }

        if (!normal.found) return false;
        step = tapStep("TO_BATTLE", normal.anchor.id, normal.match.tap_x,
                       normal.match.tap_y, 1200, "enter the battle");
        return true;
    }

    /// The team number the active pipeline wants (`daily_teams` for the daily
    /// tasks, the Mirror preset's `team_number` for `mirror_dungeon`).
    [[nodiscard]] int configuredTeamNumber() const {
        if (task == "mirror_dungeon") {
            return std::clamp(activeMirrorTeam().team_number, 1, 40);
        }
        return std::clamp(config.daily_teams, 1, 40);
    }

    /// The Mirror Dungeon preset used by the current run
    /// (`completed % mirror_teams.size()`, upstream's team queue rotation).
    [[nodiscard]] const MirrorTeamConfig& activeMirrorTeam() const {
        return config.mirrorTeamFor(completed);
    }

    /// One decision towards tapping team `team_num` in the left panel list:
    /// reset the scroll, page down 5 rows at a time (teams 6..40), then tap the
    /// row. Exact port of upstream
    /// `team_formation.py::_ordered_team_location` /
    /// `_ordered_team_click_offset` / `_team_list_reset_swipe_*`:
    ///
    ///   * the list is reset with as many downward swipes as it takes to cover
    ///     all 40 rows (`_team_list_reset_swipe_count`), each swipe ending 60*s
    ///     above the client bottom;
    ///   * page index `(num-1)/5`, `visible_start = min(page*5+1, 35)` so the
    ///     last page (teams 36..40) shows rows 35..40;
    ///   * the row offset is `72.5*s * row`, plus `36.25*s` on the last page
    ///     (`_ordered_team_click_offset`).
    bool stepTeamList(const FrameView& frame, const Hit& identify, int team_num,
                      TaskStep& step) {
        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;
        const int list_x = std::clamp(
            static_cast<int>(std::lround(static_cast<double>(identify.match.tap_x) -
                                         2150.0 * s)),
            20, fw - 20);
        const int list_y = std::clamp(
            static_cast<int>(std::lround(static_cast<double>(identify.match.tap_y) +
                                         215.0 * s)),
            40, fh - 40);
        const int first_y = std::clamp(
            static_cast<int>(std::lround(static_cast<double>(list_y) + 70.0 * s)),
            40, fh - 40);

        static constexpr int kPageSize = 5;
        static constexpr int kTeamCount = 40;
        static constexpr int kVisibleRows = 6;
        static constexpr float kRowHeight = 72.5f;
        static constexpr float kBottomOffset = kRowHeight / 2.0f;
        const int last_page_index = (kTeamCount - 1) / kPageSize;   // 7
        const int last_page_start = kTeamCount - kVisibleRows + 1;  // 35
        const int team_page = (team_num - 1) / kPageSize;
        const int visible_start = std::min(team_page * kPageSize + 1, last_page_start);
        const int row_in_page = team_num - visible_start;

        // Step 0: scroll the left team list back to the top. Upstream swipes
        // downward `reset_distance` px, `_team_list_reset_swipe_count` times, so
        // all 40 rows are reachable from the bottom too.
        const int reset_distance = std::max(
            1, static_cast<int>(std::lround(static_cast<double>(fh) -
                                            static_cast<double>(list_y) -
                                            static_cast<double>(std::lround(60.0 * s)))));
        if (team_select_step == 0) {
            team_select_step = 1;
            team_scroll_pages_done = 0;
            // Exact upstream `_team_list_reset_swipe_count`: cover the whole
            // 40-row scroll extent (`(last_page_start-1)*row - bottom_offset`)
            // with `reset_distance`-sized swipes.
            const double scroll_extent =
                (static_cast<double>(last_page_start - 1) * kRowHeight -
                 static_cast<double>(kBottomOffset)) *
                static_cast<double>(s);
            const int reset_count = std::max(
                1, static_cast<int>(std::ceil(
                       scroll_extent / static_cast<double>(reset_distance))));
            team_reset_swipes_left = reset_count - 1;
            const int drag_y2 = std::clamp(list_y + reset_distance, 60, fh - 20);
            step = swipeStep("TEAM_RESET_SCROLL", list_x, list_y, list_x, drag_y2,
                             650, "reset team list to top (" +
                                      std::to_string(reset_count) + " swipes)");
            step.anchor = id::kTeamIdentify;
            return true;
        }

        // Step 0b: finish the remaining reset swipes.
        if (team_reset_swipes_left > 0) {
            --team_reset_swipes_left;
            const int drag_y2 = std::clamp(list_y + reset_distance, 60, fh - 20);
            step = swipeStep("TEAM_RESET_SCROLL", list_x, list_y, list_x, drag_y2,
                             650, "reset team list to top (more swipes)");
            step.anchor = id::kTeamIdentify;
            return true;
        }

        // Step 1: page downward once per page (teams 6..40). Upstream's page
        // swipe distance is `72.5*5 = 362.5` px at 1440p.
        if (team_select_step == 1 && team_scroll_pages_done < team_page) {
            ++team_scroll_pages_done;
            const int swipe_start_y = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(first_y) +
                                             375.0 * s)),
                80, fh - 20);
            const int swipe_end_y = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(swipe_start_y) -
                                             kRowHeight * kPageSize * s)),
                40, fh - 40);
            step = swipeStep("TEAM_SCROLL_PAGE", list_x, swipe_start_y, list_x,
                             swipe_end_y, 750,
                             "scroll team list for team #" + std::to_string(team_num));
            step.anchor = id::kTeamIdentify;
            return true;
        }

        // Step 2: tap the target team row in the left panel and latch.
        team_select_step = 2;
        team_selected = true;
        double offset = static_cast<double>(kRowHeight) * row_in_page;
        if (team_page == last_page_index) offset += kBottomOffset;
        const int row_y = std::clamp(
            static_cast<int>(std::lround(static_cast<double>(first_y) +
                                         offset * s)),
            40, fh - 20);
        step = tapStep("TEAM_SELECT", id::kTeamIdentify, list_x, row_y, 850,
                       "select team #" + std::to_string(team_num));
        return true;
    }

    /// Upstream `team_formation.team_formation()` slot arithmetic off
    /// `teams/identify_assets`, one sinner per frame so every tap lands:
    ///   first = (identify.x - 1800*s, identify.y + 130*s), 270*s per column
    ///   (6 per row) and 500*s per row. `s = frame.height / 1440`.
    bool stepSinnerFormation(const FrameView& frame, const Hit& identify,
                             const MirrorTeamConfig& team, TaskStep& step) {
        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;

        // Upstream `clean_team()` (`team_formation.py:33-47`):
        // Step 0: tap the Clear Selection button at `[identify.x, identify.y + 600*s]`.
        // Step 1: confirm `teams/clear_selection_confirm_assets` if the modal opens.
        if (mirror_clean_step == 0) {
            mirror_clean_step = 1;
            Hit clear = find(frame, id::kTeamClearSelection);
            if (clear.found) {
                mirror_clean_step = 2;
                step = tapStep("TEAM_CLEAR_SELECTION", id::kTeamClearSelection,
                               clear.match.tap_x, clear.match.tap_y, 600,
                               "confirm clearing the current sinner selection");
                return true;
            }
            const int clear_x = std::clamp(identify.match.tap_x, 10, fw - 10);
            const int clear_y = std::clamp(
                static_cast<int>(std::lround(identify.match.tap_y + 600.0f * s)),
                10, fh - 10);
            step = tapStep("TEAM_CLEAR_BUTTON", id::kTeamIdentify, clear_x,
                           clear_y, 600, "tap clear sinner selection");
            return true;
        }
        if (mirror_clean_step == 1) {
            mirror_clean_step = 2;
            Hit clear = find(frame, id::kTeamClearSelection);
            if (clear.found) {
                step = tapStep("TEAM_CLEAR_SELECTION", id::kTeamClearSelection,
                               clear.match.tap_x, clear.match.tap_y, 600,
                               "confirm clearing the current sinner selection");
                return true;
            }
        }

        if (mirror_sinner_cursor >= static_cast<int>(team.sinners_order.size())) {
            return false;
        }

        const int sinner_id = team.sinners_order[
            static_cast<std::size_t>(mirror_sinner_cursor++)];
        const int first_x = static_cast<int>(
            std::lround(identify.match.tap_x - 1800.0f * s));
        const int first_y = static_cast<int>(
            std::lround(identify.match.tap_y + 130.0f * s));
        const int index = std::clamp(sinner_id, 1, 12) - 1;
        const int col = index % 6;
        const int row = index / 6;
        const int slot_x = std::clamp(
            static_cast<int>(std::lround(first_x + 270.0f * s * static_cast<float>(col))),
            10, fw - 10);
        const int slot_y = std::clamp(
            static_cast<int>(std::lround(first_y + 500.0f * s * static_cast<float>(row))),
            10, fh - 10);
        step = tapStep("TEAM_FORMATION", id::kTeamIdentify, slot_x, slot_y, 250,
                       "place sinner #" + std::to_string(sinner_id) + " in the team");
        return true;
    }

    /// Mirror Dungeon entry team selection (`mirror.py:371 & 1127-1168`,
    /// `select_mirror_team()`):
    ///   - `select_team_stars_assets` is a page-detector icon, NEVER a button.
    ///   - Upstream ONLY runs `select_battle_team(team_number)` here and then
    ///     confirms (`level_confirm_assets` / `enter_mirror_confirm` /
    ///     `select_team_confirm_assets`). It NEVER taps sinner portraits on this
    ///     page (that opens the Identity/E.G.O drawer; sinner formation only
    ///     runs on the in-dungeon `TO BATTLE` screen).
    bool handleMirrorTeam(const FrameView& frame, TaskStep& step) {
        if (task != "mirror_dungeon") return false;
        // Starlight page owns the frame once coins appear.
        if (findWide(frame, id::kMirrorStarCoins).found) return false;

        // Which screen are we actually on? `enter_mirror_confirm` and
        // `level_confirm_assets` are crop-like plates that false-match the Shop
        // / reward art, so they are only ever tapped on the Mirror Team page.
        const bool on_mirror_team_page =
            find(frame, id::kMirrorTeamStars).found ||
            find(frame, id::kMirrorTeamConfirm).found;
        if (!on_mirror_team_page) return false;

        Hit level_confirm = find(frame, id::kMirrorLevelConfirm);
        if (level_confirm.found) {
            step = tapStep("MIRROR_TEAM_LEVEL_CONFIRM", id::kMirrorLevelConfirm,
                           level_confirm.match.tap_x, level_confirm.match.tap_y,
                           900, "confirm mirror team level notice");
            return true;
        }
        Hit enter_confirm = find(frame, id::kMirrorEnterMirrorConfirm);
        if (enter_confirm.found) {
            step = tapStep("MIRROR_TEAM_ENTER_CONFIRM",
                           id::kMirrorEnterMirrorConfirm,
                           enter_confirm.match.tap_x, enter_confirm.match.tap_y,
                           900, "confirm entering mirror dungeon");
            return true;
        }

        Hit identify = find(frame, id::kTeamIdentify);
        if (identify.found && !team_selected) {
            return stepTeamList(frame, identify, configuredTeamNumber(), step);
        }

        Hit confirm = find(frame, id::kMirrorTeamConfirm);
        if (confirm.found &&
            tapsOf(id::kMirrorTeamConfirm) < tapBudgetFor(id::kMirrorTeamConfirm)) {
            noteTapOf(id::kMirrorTeamConfirm);
            step = tapStep("MIRROR_TEAM_CONFIRM", id::kMirrorTeamConfirm,
                           confirm.match.tap_x, confirm.match.tap_y, 1200,
                           "confirm mirror team selection");
            return true;
        }
        return false;
    }

    // ---- daily: Enkephalin ---------------------------------------------

    /// The enkephalin ladder finished but `lunacy_refresh_count > 0`: run
    /// upstream `make_enkephalin_module.py::lunacy_to_enkephalin` once, then
    /// convert the modules again. One decision per frame.
    ///
    ///   `enkephalin/use_lunacy_assets` -> `lunacy_spend_{26,52,78}_assets`
    ///   -> `enkephalin/enkephalin_confirm_assets`, repeated
    ///   `lunacy_refresh_count` times, then cancel back to the module ladder.
    TaskStep runLunacyRefresh(const FrameView& frame) {
        const int wanted = std::clamp(config.lunacy_refresh_count, 0, 3);
        if (wanted <= 0 || lunacy_refreshes_done >= wanted) {
            return doneStep("enkephalin + lunacy refresh complete");
        }
        if (!lunacy_refresh_started) {
            // The module panel must be open first (upstream
            // `make_enkephalin_module(cancel=False, skip=False)`).
            if (!enkephalinReady(frame) && !atLobby(frame)) {
                return backToLobby(frame, "LUNACY_REFRESH");
            }
            Hit open = find(frame, id::kEnkephalinLunacy);
            if (!open.found) {
                open = find(frame, id::kEnkephalinUseLunacy);
            }
            if (open.found) {
                lunacy_refresh_started = true;
                return tapStep("LUNACY_REFRESH", open.anchor.id, open.match.tap_x,
                               open.match.tap_y, 900,
                               "open the lunacy -> enkephalin exchange");
            }
            // Get to the panel the normal way: the lobby box.
            Hit box = find(frame, id::kEnkephalinBox);
            if (box.found) {
                return tapStep("LUNACY_REFRESH", id::kEnkephalinBox,
                               box.match.tap_x, box.match.tap_y, 900,
                               "open the enkephalin panel");
            }
            return waitStep("LUNACY_REFRESH", 500,
                            "waiting for the enkephalin panel");
        }

        // One refresh per frame: the spend amount ladder is 1->26, 2->52,
        // 3->78 lunacy.
        const int step_index = std::clamp(lunacy_refreshes_done + 1, 1, 3);
        const char* spend = step_index == 1   ? id::kEnkephalinLunacySpend26
                            : step_index == 2 ? id::kEnkephalinLunacySpend52
                                              : id::kEnkephalinLunacySpend78;
        Hit confirm = find(frame, id::kEnkephalinConfirm);
        if (confirm.found) {
            ++lunacy_refreshes_done;
            lunacy_refresh_started = lunacy_refreshes_done < wanted;
            return tapStep("LUNACY_REFRESH", id::kEnkephalinConfirm,
                           confirm.match.tap_x, confirm.match.tap_y, 1000,
                           "confirm lunacy refresh " +
                               std::to_string(lunacy_refreshes_done) + "/" +
                               std::to_string(wanted));
        }
        Hit spend_btn = find(frame, spend);
        if (spend_btn.found) {
            return tapStep("LUNACY_REFRESH", spend, spend_btn.match.tap_x,
                           spend_btn.match.tap_y, 900,
                           "spend " + std::to_string(step_index * 26) +
                               " lunacy for enkephalin");
        }
        Hit use_lunacy = find(frame, id::kEnkephalinUseLunacy);
        if (use_lunacy.found) {
            return tapStep("LUNACY_REFRESH", id::kEnkephalinUseLunacy,
                           use_lunacy.match.tap_x, use_lunacy.match.tap_y, 900,
                           "open the lunacy -> enkephalin exchange");
        }
        return waitStep("LUNACY_REFRESH", 500,
                        "waiting for the lunacy spend buttons");
    }

    /// "Can the Enkephalin ladder start right here?" - the panel is open (all in
    /// / confirm / cancel / use lunacy) or the lobby box is on screen.
    bool enkephalinReady(const FrameView& frame) {
        static const char* const ids[] = {id::kEnkephalinAllIn, id::kEnkephalinConfirm,
                                         id::kEnkephalinCancel, id::kEnkephalinUseLunacy,
                                         id::kEnkephalinBox};
        for (const char* anchor_id : ids) {
            if (find(frame, anchor_id).found) return true;
        }
        return false;
    }

    /// Mid-scene entry: `daily_enkephalin` may be started on the Drive panel, the
    /// Sinners page, the mail box, a story scene or the title screen. Upstream
    /// always runs `back_init_menu()` first; so do we - but only when needed so a
    /// start on the lobby costs no extra tap.
    TaskStep runEnkephalin(const FrameView& frame) {
        if (!enkephalinReady(frame) && !atLobby(frame)) {
            return backToLobby(frame, "BACK_TO_LOBBY");
        }

        const EnkephalinObservation obs =
            anchors.observeEnkephalin(frame, true, !enkephalin.allInClicked());
        const EnkephalinDecision decision = enkephalin.decide(obs);

        switch (decision.action) {
            case EnkephalinDecision::Action::Tap: {
                TaskStep step = tapStep(decision.state, decision.anchor, decision.x,
                                        decision.y, decision.wait_ms, decision.message);
                return step;
            }
            case EnkephalinDecision::Action::Done:
                // Upstream `lunacy_to_enkephalin` runs right after the module
                // conversion; the same native step covers it.
                if (config.lunacy_refresh_count > 0 &&
                    lunacy_refreshes_done < config.lunacy_refresh_count) {
                    lunacy_refresh_started = false;
                    return runLunacyRefresh(frame);
                }
                return doneStep(decision.message);
            case EnkephalinDecision::Action::Wait: {
                TaskStep step = waitStep(decision.state,
                                         decision.wait_ms > 0 ? decision.wait_ms : 400,
                                         decision.message);
                step.anchor = decision.anchor;
                step.matched = !decision.anchor.empty();
                return step;
            }
            case EnkephalinDecision::Action::Idle:
            default:
                return waitStep("LOBBY", 400, "enkephalin: nothing matched");
        }
    }

    // ---- daily: EXP luxcavation ----------------------------------------

    /// Upstream `luxcavation.py::_prepare_continuous_combat_count`: open the
    /// continuous-combat box and press the "up" button `batch_size - 1` times so
    /// the stage runs `batch_size` battles in a row. Returns true when this frame
    /// has been consumed (a tap or a settle wait); false once the count is armed
    /// and the pipeline may enter the stage.
    ///
    /// Until the increase button has been tapped every needed time the pipeline
    /// must not enter the stage, so an armed-but-not-finished state emits waits.
    bool stepContinuousCombat(const FrameView& frame, TaskStep& step) {
        const int batch_size = std::clamp(config.continuous_combat_count, 2, 99);
        if (!continuous_combat_armed) {
            // EXP's box is not a static anchor upstream: both the EXP and Thread
            // entries live on the stage card, so the thread box sprite is the
            // shared hint for opening the widget.
            Hit box = findWide(frame, id::kThreadContinuousCombatShow, 0.85f);
            if (!box.found) box = findWide(frame, id::kContinuousCombatUp, 0.85f);
            if (box.found) {
                continuous_combat_armed = true;
                continuous_batch_size = batch_size;
                step = tapStep("CONTINUOUS_COMBAT", box.anchor.id, box.match.tap_x,
                               box.match.tap_y, 700,
                               "open the continuous-combat settings");
                return true;
            }
            return false;
        }
        if (continuous_batch_size > 1) {
            Hit up = findWide(frame, id::kContinuousCombatUp, 0.85f);
            if (up.found) {
                --continuous_batch_size;
                step = tapStep("CONTINUOUS_COMBAT", id::kContinuousCombatUp,
                               up.match.tap_x, up.match.tap_y, 700,
                               "raise the continuous-combat count (remaining " +
                                   std::to_string(continuous_batch_size - 1) + ")");
                return true;
            }
            // The up button is animating: give it a frame. Once it has been
            // missing for a beat, accept the reached count and enter the stage
            // (a build whose up sprite never matches must not stall the task).
            if (++continuous_up_misses >= 3) {
                continuous_up_misses = 0;
                continuous_batch_size = batch_size;
                return false;
            }
            step = waitStep("CONTINUOUS_COMBAT", 400,
                            "waiting for the continuous-combat up button");
            return true;
        }
        // Armed at the requested count: enter the stage and remember the batch.
        continuous_batch_size = batch_size;
        return false;
    }

    TaskStep runExp(const FrameView& frame) {
        if (handleCombat(frame, last_combat_step)) return last_combat_step;
        if (combat_finished) {
            combat_finished = false;
            team_selected = false;
            team_select_step = 0;
            team_scroll_pages_done = 0;
            key_stage = 0;
            // Continuous combat runs `batch_size` battles per entry.
            completed += std::max(1, continuous_batch_size);
            continuous_batch_size = 1;
            continuous_combat_armed = false;
            pick_attempts = 0;
            stage = completed < std::max(1, config.exp_count) ? kExpPick : kExpBack;
        }

        switch (stage) {
            case kExpLobby: {
                // Mid-scene entry: `daily_exp` can be started on ANY screen.
                // Match the cheapest state first, then walk back to the lobby.
                if (battleScreenVisible(frame)) {
                    stage = kExpCombat;
                    return waitStep("BATTLE", 250, "battle already running");
                }
                if (teamScreenVisible(frame)) {
                    stage = kExpTeam;
                    team_selected = false;
                    team_select_step = 0;
                    team_scroll_pages_done = 0;
                    return waitStep("TEAM", 250, "team screen already open");
                }
                if (!matchAll(frame, id::kExpEnter).empty()) {
                    stage = kExpPick;
                    return waitStep("PICK_STAGE", 250, "exp stage list already open");
                }
                if (find(frame, id::kLuxcavation).found) {
                    stage = kExpLux;
                    return waitStep("OPEN_LUXCAVATION", 250,
                                    "luxcavation screen already open");
                }
                if (atLobby(frame)) {
                    stage = kExpDrive;
                    return waitStep("LOBBY", 250, "lobby detected");
                }
                return backToLobby(frame, "BACK_TO_LOBBY");
            }
            case kExpDrive: {
                Hit drive = find(frame, id::kDrive);
                if (drive.found) {
                    stage = kExpLux;
                    return tapStep("OPEN_DRIVE", id::kDrive, drive.match.tap_x,
                                   drive.match.tap_y, 900, "open the drive panel");
                }
                if (find(frame, id::kLuxcavation).found) {
                    stage = kExpLux;
                    return waitStep("OPEN_DRIVE", 250, "drive panel already open");
                }
                return waitStep("OPEN_DRIVE", 500, "waiting for the lobby drive button");
            }
            case kExpLux: {
                Hit tab = find(frame, id::kLuxcavation);
                if (tab.found) {
                    stage = kExpPick;
                    return tapStep("OPEN_LUXCAVATION", id::kLuxcavation,
                                   tab.match.tap_x, tab.match.tap_y, 900,
                                   "open the luxcavation tab");
                }
                return waitStep("OPEN_LUXCAVATION", 500,
                                "waiting for the luxcavation tab");
            }
            case kExpPick: {
                // Continuous combat: arm the batch size before entering the
                // stage (`luxcavation.py::_prepare_continuous_combat_count`).
                // While the widget is still being configured the stage tap waits.
                if (config.use_continuous_combat && config.continuous_combat_count > 1) {
                    if (stepContinuousCombat(frame, last_combat_step)) return last_combat_step;
                }
                const std::vector<AnchorMatch> hits = matchAll(frame, id::kExpEnter);
                if (!hits.empty()) {
                    // Highest EXP stage = rightmost entry (upstream AALC sorts
                    // exp_enter by x DESC, tie-breaking by y DESC). When a tap
                    // fails to open the team screen, the next-best stage is
                    // tried (`pick_attempts` / `pick_skip`).
                    std::vector<AnchorMatch> sorted = hits;
                    std::sort(sorted.begin(), sorted.end(),
                              [](const AnchorMatch& a, const AnchorMatch& b) {
                                  if (a.tap_x != b.tap_x) return a.tap_x > b.tap_x;
                                  return a.tap_y > b.tap_y;
                              });
                    const std::size_t index = std::min<std::size_t>(
                        static_cast<std::size_t>(pick_skip), sorted.size() - 1);
                    const AnchorMatch& best = sorted[index];
                    stage = kExpTeam;
                    team_selected = false;
                    team_select_step = 0;
                    team_scroll_pages_done = 0;
                    return tapStep("PICK_STAGE", id::kExpEnter, best.tap_x,
                                   best.tap_y, 900,
                                   "pick the highest EXP stage");
                }
                if (find(frame, id::kTeamIdentify).found ||
                    find(frame, id::kToBattleNormal).found) {
                    stage = kExpTeam;
                    return waitStep("PICK_STAGE", 250, "stage already selected");
                }
                Hit lux = find(frame, id::kLuxcavation);
                if (lux.found) {
                    return tapStep("OPEN_LUXCAVATION", id::kLuxcavation,
                                   lux.match.tap_x, lux.match.tap_y, 900,
                                   "re-open the luxcavation tab");
                }
                return waitStep("PICK_STAGE", 500, "waiting for the EXP stage list");
            }
            case kExpTeam: {
                if (handleToBattle(frame, last_combat_step)) {
                    if (last_combat_step.state == "TO_BATTLE") stage = kExpCombat;
                    return last_combat_step;
                }
                // The stage tap did not open the team screen: fall back to the
                // next stage after three misses.
                if (++pick_attempts >= 3) {
                    pick_attempts = 0;
                    if (pick_skip < 2) ++pick_skip;
                    stage = kExpPick;
                    return waitStep("PICK_STAGE", 400,
                                    "stage did not open; trying the next one");
                }
                return waitStep("TEAM", 400, "waiting for the team / battle button");
            }
            case kExpCombat: {
                if (handleCombat(frame, last_combat_step)) return last_combat_step;
                return waitStep("BATTLE", 400, "waiting for the battle screen");
            }
            case kExpBack:
            default: {
                if (atLobby(frame)) return doneStep("exp luxcavation complete");
                return backToLobby(frame, "BACK_TO_LOBBY");
            }
        }
    }

    // ---- daily: Thread luxcavation -------------------------------------

    TaskStep runThread(const FrameView& frame) {
        if (handleCombat(frame, last_combat_step)) return last_combat_step;
        if (combat_finished) {
            combat_finished = false;
            team_selected = false;
            team_select_step = 0;
            team_scroll_pages_done = 0;
            scroll_tries = 0;
            pick_attempts = 0;
            pick_skip = 0;
            key_stage = 0;
            completed += std::max(1, continuous_batch_size);
            continuous_batch_size = 1;
            continuous_combat_armed = false;
            // After a Thread Luxcavation battle finishes, Limbus returns to
            // the outer Thread Luxcavation screen (`thread_enter_up80_assets`),
            // NOT the already-open `thread_consume` stage list!
            stage = completed < std::max(1, config.thread_count) ? kThreadEnter
                                                                 : kThreadBack;
        }

        switch (stage) {
            case kThreadLobby: {
                // Mid-scene entry, exactly like `daily_exp`.
                if (battleScreenVisible(frame)) {
                    stage = kThreadCombat;
                    return waitStep("BATTLE", 250, "battle already running");
                }
                if (teamScreenVisible(frame)) {
                    stage = kThreadTeam;
                    team_selected = false;
                    team_select_step = 0;
                    team_scroll_pages_done = 0;
                    return waitStep("TEAM", 250, "team screen already open");
                }
                if (!matchAll(frame, id::kThreadConsume, 60).empty()) {
                    stage = kThreadPick;
                    return waitStep("PICK_THREAD_STAGE", 250,
                                    "thread stage list already open");
                }
                if (find(frame, id::kThreadEnterUp80).found ||
                    find(frame, id::kThreadEnter).found) {
                    stage = kThreadEnter;
                    return waitStep("OPEN_THREAD_STAGE", 250,
                                    "thread stage screen already open");
                }
                if (find(frame, id::kThreadTab).found ||
                    find(frame, id::kLuxcavation).found) {
                    stage = kThreadLux;
                    return waitStep("OPEN_THREAD_TAB", 250,
                                    "luxcavation screen already open");
                }
                if (atLobby(frame)) {
                    stage = kThreadDrive;
                    return waitStep("LOBBY", 250, "lobby detected");
                }
                return backToLobby(frame, "BACK_TO_LOBBY");
            }
            case kThreadDrive: {
                Hit drive = find(frame, id::kDrive);
                if (drive.found) {
                    stage = kThreadLux;
                    return tapStep("OPEN_DRIVE", id::kDrive, drive.match.tap_x,
                                   drive.match.tap_y, 900, "open the drive panel");
                }
                if (find(frame, id::kLuxcavation).found) {
                    stage = kThreadLux;
                    return waitStep("OPEN_DRIVE", 250, "drive panel already open");
                }
                return waitStep("OPEN_DRIVE", 500, "waiting for the lobby drive button");
            }
            case kThreadLux: {
                Hit tab = find(frame, id::kThreadTab);
                if (tab.found) {
                    stage = kThreadEnter;
                    return tapStep("OPEN_THREAD_TAB", id::kThreadTab, tab.match.tap_x,
                                   tab.match.tap_y, 900, "open the thread luxcavation tab");
                }
                Hit lux = find(frame, id::kLuxcavation);
                if (lux.found) {
                    return tapStep("OPEN_THREAD_TAB", id::kLuxcavation,
                                   lux.match.tap_x, lux.match.tap_y, 900,
                                   "open the luxcavation tab");
                }
                return waitStep("OPEN_THREAD_TAB", 500,
                                "waiting for the luxcavation tabs");
            }
            case kThreadEnter: {
                // If the stage-consume modal is already open (e.g. a build that
                // keeps the modal open after battle), jump straight to picking.
                if (!matchAll(frame, id::kThreadConsume, 60).empty()) {
                    stage = kThreadPick;
                    return waitStep("PICK_THREAD_STAGE", 150,
                                    "thread stage list already open");
                }
                // Continuous combat is set on the outer thread card BEFORE the
                // stage list opens (upstream `luxcavation.py:170-176`).
                if (config.use_continuous_combat && config.continuous_combat_count > 1) {
                    if (stepContinuousCombat(frame, last_combat_step)) return last_combat_step;
                }
                Hit up80 = find(frame, id::kThreadEnterUp80);
                if (up80.found) {
                    stage = kThreadPick;
                    return tapStep("OPEN_THREAD_STAGE", id::kThreadEnterUp80,
                                   up80.match.tap_x, up80.match.tap_y + 40, 900,
                                   "open the >80 thread stage");
                }
                Hit enter = find(frame, id::kThreadEnter);
                if (enter.found) {
                    stage = kThreadPick;
                    return tapStep("OPEN_THREAD_STAGE", id::kThreadEnter,
                                   enter.match.tap_x, enter.match.tap_y, 900,
                                   "open the thread stage");
                }
                // Post-battle return can occasionally land on the EXP tab or
                // Drive screen (matching upstream `luxcavation.py:229-233`).
                Hit tab = find(frame, id::kThreadTab);
                if (tab.found) {
                    return tapStep("OPEN_THREAD_TAB", id::kThreadTab, tab.match.tap_x,
                                   tab.match.tap_y, 900, "re-open the thread tab");
                }
                Hit lux = find(frame, id::kLuxcavation);
                if (lux.found) {
                    return tapStep("OPEN_THREAD_TAB", id::kLuxcavation,
                                   lux.match.tap_x, lux.match.tap_y, 900,
                                   "re-open the luxcavation tab");
                }
                // Only scroll when the scrollbar is actually visible (or after
                // several idle frames so we never swipe blindly during a
                // post-battle fade-in).
                Hit bar = find(frame, id::kThreadScrollBar);
                if (scroll_tries < 3 && (bar.found || idle_ticks >= 4)) {
                    ++scroll_tries;
                    const int x = bar.found
                                      ? bar.match.tap_x + 10
                                      : (frame.width > 0 ? frame.width / 2 : 640);
                    return swipeStep("SCROLL_THREAD_LIST", x, 240, x, 560, 900,
                                     "drag the thread stage list down");
                }
                return waitStep("OPEN_THREAD_STAGE", 500,
                                "waiting for the >80 thread stage button");
            }
            case kThreadPick: {
                const std::vector<AnchorMatch> hits =
                    matchAll(frame, id::kThreadConsume, 60);
                std::vector<AnchorMatch> right;
                for (const AnchorMatch& hit : hits) {
                    if (hit.tap_x < 640) continue;  // upstream: only the right column
                    right.push_back(hit);
                }
                std::sort(right.begin(), right.end(),
                          [](const AnchorMatch& a, const AnchorMatch& b) {
                              return a.tap_y > b.tap_y;
                          });
                if (!right.empty()) {
                    const std::size_t index = std::min<std::size_t>(
                        static_cast<std::size_t>(pick_skip), right.size() - 1);
                    stage = kThreadTeam;
                    pick_attempts = 0;
                    return tapStep("PICK_THREAD_STAGE", id::kThreadConsume,
                                   right[index].tap_x, right[index].tap_y, 900,
                                   "pick the highest thread stage");
                }
                if (!hits.empty()) {
                    // Nothing in the right column: use the best overall hit.
                    const AnchorMatch& fallback = hits.front();
                    stage = kThreadTeam;
                    pick_attempts = 0;
                    return tapStep("PICK_THREAD_STAGE", id::kThreadConsume,
                                   fallback.tap_x, fallback.tap_y, 900,
                                   "pick thread stage (single column)");
                }
                if (find(frame, id::kTeamIdentify).found ||
                    find(frame, id::kToBattleNormal).found) {
                    stage = kThreadTeam;
                    return waitStep("PICK_THREAD_STAGE", 250, "stage already selected");
                }
                // Recover if the outer Thread Luxcavation screen is still up
                // (e.g. a swallowed tap on `thread_enter_up80_assets`).
                if (find(frame, id::kThreadEnterUp80).found ||
                    find(frame, id::kThreadEnter).found ||
                    find(frame, id::kThreadTab).found) {
                    stage = kThreadEnter;
                    return waitStep("OPEN_THREAD_STAGE", 200,
                                    "returning to outer thread stage button");
                }
                return waitStep("PICK_THREAD_STAGE", 500,
                                "waiting for the thread stage list");
            }
            case kThreadTeam: {
                if (handleToBattle(frame, last_combat_step)) {
                    if (last_combat_step.state == "TO_BATTLE") stage = kThreadCombat;
                    return last_combat_step;
                }
                if (++pick_attempts >= 3) {
                    pick_attempts = 0;
                    if (pick_skip < 2) ++pick_skip;
                    stage = kThreadPick;
                    return waitStep("PICK_THREAD_STAGE", 400,
                                    "thread stage did not open; trying the next one");
                }
                return waitStep("TEAM", 400, "waiting for the team / battle button");
            }
            case kThreadCombat: {
                if (handleCombat(frame, last_combat_step)) return last_combat_step;
                return waitStep("BATTLE", 400, "waiting for the battle screen");
            }
            case kThreadBack:
            default: {
                if (atLobby(frame)) return doneStep("thread luxcavation complete");
                return backToLobby(frame, "BACK_TO_LOBBY");
            }
        }
    }

    // ---- daily: rewards -------------------------------------------------

    /// The bottom-nav `Window` (tab #1) button spot: the manifest `tap` entry
    /// (825, 636 on the 1280x720 base) scaled to the frame. The sprite itself
    /// scores ~0.7 on some live builds while the nav bar is clearly on screen
    /// (`drive` + `mail` matched), so the pipeline may tap this fixed point to
    /// force tab #1 — exactly upstream `click_element`'s semantics, which is a
    /// harmless no-op when `Window` is already the active tab.
    void windowTabPoint(const FrameView& frame, int& x, int& y) const {
        const AnchorDef def = anchors.anchorById(id::kWindow);
        float base_x = 825.0f;
        float base_y = 636.0f;
        if (def.valid() && def.has_tap) {
            base_x = static_cast<float>(def.tap_x);
            base_y = static_cast<float>(def.tap_y);
        }
        const float sx = static_cast<float>(frame.width > 0 ? frame.width : 1280) /
                         1280.0f;
        const float sy = static_cast<float>(frame.height > 0 ? frame.height : 720) /
                         720.0f;
        x = static_cast<int>(std::lround(base_x * sx));
        y = static_cast<int>(std::lround(base_y * sy));
    }

    /// Upstream `get_prize.get_pass_prize` entry: the Season banner art changes
    /// every season, so the template only scores ~0.68 on a live phone. Upstream
    /// therefore checks the lobby and taps the *fixed* `home/season_assets`
    /// anchor coordinates instead of trusting the match.
    void seasonAnchorPoint(const AnchorDef& season_def, const FrameView& frame, int& x,
                           int& y) const {
        // Manifest base resolution (the `tap` entry, e.g. 1046x191).
        float base_x = 1046.0f;
        float base_y = 191.0f;
        if (season_def.valid() && season_def.has_tap) {
            base_x = static_cast<float>(season_def.tap_x);
            base_y = static_cast<float>(season_def.tap_y);
        }
        const float sx = static_cast<float>(frame.width > 0 ? frame.width : 1280) /
                         1280.0f;
        const float sy = static_cast<float>(frame.height > 0 ? frame.height : 720) /
                         720.0f;
        x = static_cast<int>(std::lround(base_x * sx));
        y = static_cast<int>(std::lround(base_y * sy));
    }

    /// The battle pass page (mission tabs or the reward track) is on screen.
    bool passPageVisible(const FrameView& frame) {
        static const char* const pass_ids[] = {
            id::kPassMissions, id::kPassBattlePass,  id::kPassDaily,
            id::kPassDaily2,   id::kPassWeekly,      id::kPassWeekly2,
            id::kPassSeasonal, id::kPassSeasonal2,   id::kPassClaimAll};
        for (const char* pass_id : pass_ids) {
            if (probe(frame, pass_id, SearchWindow::Normal).found) return true;
        }
        return false;
    }

    /// At least one mission tab (Daily/Weekly/Seasonal) is visibly rendered.
    bool passMissionTabsVisible(const FrameView& frame) {
        static const char* const tab_ids[] = {
            id::kPassDaily,    id::kPassDaily2,    id::kPassWeekly,
            id::kPassWeekly2,  id::kPassSeasonal,  id::kPassSeasonal2};
        for (const char* tab_id : tab_ids) {
            if (probe(frame, tab_id, SearchWindow::Normal).found) return true;
        }
        return false;
    }

    // ---- pass mission coins (`pass/pass_coin`) ---------------------------
    //
    // Upstream `get_prize.py` never treats `pass/pass_coin` as a loop
    // condition! `_claim_pass_missions()` taps every visible coin exactly ONCE
    // (sorted by y) and the *tab* loop only re-claims while the tab badge ROI
    // still reports an unclaimed red dot. The coin sprite is status art: Limbus
    // keeps it on mission rows that are already claimed (or that cannot be
    // claimed yet), which is exactly what made the live phone tap `[367, 312]`
    // forever. These helpers implement the same "bounded claims per tab" rule.

    /// Upstream `find_regions_by_color(tab_roi, pass_red_dot_mask, ...)` for one
    /// tab badge. ROI/area/dist scale by `frame.height / 1440`, exactly like
    /// `get_prize.py`'s `PASS_DAILY_DOT_ROI` triple. Only real pixels can be
    /// measured; scripted host screens report "no dot" so a scripted sweep still
    /// opens every tab.
    bool passTabHasRedDot(const FrameView& frame, int tab_step) const {
        if (tab_step < 0 || tab_step > 2) return false;
        if (anchor_source != nullptr || !frame.valid()) return true;
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;
        const std::vector<ColorRegion> dots = findRedRegions(
            frame, static_cast<int>(std::lround(520.0 * s)),
            static_cast<int>(std::lround((365.0 + 285.0 * tab_step) * s)),
            static_cast<int>(std::lround(95.0 * s)),
            static_cast<int>(std::lround((tab_step == 0 ? 75.0 : 85.0) * s)),
            110, 100, 30, 30,
            std::max(40, static_cast<int>(std::lround(
                             static_cast<double>(kPassDotMinAreaBase) * s * s))),
            std::max(20, static_cast<int>(std::lround(
                             static_cast<double>(kPassDotMinDistBase) * s))));
        return !dots.empty();
    }

    bool passCoinTappedAt(int x, int y) const {
        for (const auto& spot : pass_coins_tapped) {
            const int dx = spot.first - x;
            const int dy = spot.second - y;
            // ~30 px in base coordinates, scaled like every other geometry.
            if (dx * dx + dy * dy <= 30 * 30) return true;
        }
        return false;
    }

    /// One decision that taps a still-un-tapped `pass/pass_coin` spot, bounded
    /// per tab. Returns false when the tab's tap budget is spent (or every
    /// visible coin was already tapped), so the caller advances the tab exactly
    /// like upstream's "no dot left" `break`.
    bool tryClaimPassCoins(const FrameView& frame, const std::string& tab_name,
                           TaskStep& step,
                           int budget = kPassCoinTapBudget) {
        if (pass_coin_taps_this_tab >= budget) return false;
        std::vector<AnchorMatch> coins = matchAll(frame, id::kPassCoins);
        if (coins.empty()) return false;
        // Upstream clicks `sorted(positions, key=lambda p: p[1])`: top first.
        std::stable_sort(coins.begin(), coins.end(),
                         [](const AnchorMatch& a, const AnchorMatch& b) {
                             if (a.tap_y != b.tap_y) return a.tap_y < b.tap_y;
                             return a.tap_x < b.tap_x;
                         });
        for (const AnchorMatch& coin : coins) {
            if (passCoinTappedAt(coin.tap_x, coin.tap_y)) continue;
            ++pass_coin_taps_this_tab;
            pass_coins_tapped.emplace_back(coin.tap_x, coin.tap_y);
            step = tapStep("CLAIM_PASS_COINS", id::kPassCoins, coin.tap_x,
                           coin.tap_y, 900,
                           "claim the " + tab_name + " pass mission coins (" +
                               std::to_string(pass_coin_taps_this_tab) + "/" +
                               std::to_string(budget) + ")");
            return true;
        }
        return false;
    }

    /// Resets the per-tab coin budget (a new tab starts fresh). `pass_tab_step`
    /// is the only thing that advances; this never rewinds it, so a tab can
    /// never be claimed twice in one sweep.
    void beginPassTab() {
        pass_coin_taps_this_tab = 0;
        pass_coins_tapped.clear();
        pass_tab_probes = 0;
        pass_tab_open_misses = 0;
    }

    /// Nothing left to do: finish on the lobby, otherwise walk back to it.
    TaskStep finishRewards(const FrameView& frame) {
        if (atLobby(frame)) return doneStep("rewards complete");
        return backToLobby(frame, "BACK_TO_LOBBY");
    }

    TaskStep runRewards(const FrameView& frame) {
        if (handleCombat(frame, last_combat_step)) return last_combat_step;

        switch (stage) {
            case kRewardLobby: {
                // Mid-scene entry: already on mail -> claim; already on the battle
                // pass -> claim; otherwise make sure we are on the 1st top-level
                // tab (`Window`) by tapping `home/window_assets` once (upstream
                // `back_init_menu.py:42`: `click_element("home/window_assets")`).
                if (find(frame, id::kMailClaimAll).found ||
                    find(frame, id::kMailClose).found) {
                    stage = kRewardMailClaim;
                    return waitStep("MAIL_CLAIM", 250, "mail box already open");
                }
                if (passPageVisible(frame)) {
                    stage = kRewardPass;
                    return waitStep("OPEN_MISSIONS", 250, "battle pass already open");
                }
                // The nav bar alone cannot tell `Window` (tab #1, where the
                // Season banner lives) apart from `Sinners` / `Drive` / `Theater`
                // / `Extract` / `Dispenser` — every tab shows `window_assets`,
                // `drive_assets`, `mail_assets`. So the pipeline NEVER trusts
                // the nav bar: it taps `home/window_assets` once, exactly like
                // upstream `back_init_menu.py:42`. On `Window` that tap is a
                // harmless no-op; on any other tab it switches to tab #1.
                if (!window_tab_confirmed) {
                    Hit win = probe(frame, id::kWindow, SearchWindow::Normal);
                    if (win.found) {
                        window_tab_confirmed = true;
                        stage = kRewardMail;
                        return tapStep("OPEN_WINDOW", id::kWindow, win.match.tap_x,
                                       win.match.tap_y, 900,
                                       "switch to the 1st top-level tab (Window)");
                    }
                    if (atLobby(frame)) {
                        // The shell is proven (`drive` + `mail`) but the small
                        // `window` sprite scored low: tap the nav bar's fixed
                        // Window spot instead of trusting the sprite.
                        int x = 0;
                        int y = 0;
                        windowTabPoint(frame, x, y);
                        window_tab_confirmed = true;
                        stage = kRewardMail;
                        return tapStep("OPEN_WINDOW", id::kWindow, x, y, 900,
                                       "switch to the 1st top-level tab (Window, "
                                       "fixed nav point)");
                    }
                }
                if (atLobby(frame)) {
                    stage = kRewardMail;
                    return waitStep("LOBBY", 250, "lobby detected");
                }
                return backToLobby(frame, "BACK_TO_LOBBY");
            }
            case kRewardMail: {
                if (!config.claim_mail_reward) {
                    stage = kRewardSeason;
                    return waitStep("MAIL", 250, "mail rewards disabled in the config");
                }
                Hit mail = find(frame, id::kMail);
                if (mail.found) {
                    stage = kRewardMailClaim;
                    return tapStep("OPEN_MAIL", id::kMail, mail.match.tap_x,
                                   mail.match.tap_y, 1200, "open the mail box");
                }
                stage = kRewardSeason;
                return waitStep("MAIL", 250, "mail box unavailable; skipping");
            }
            case kRewardMailClaim: {
                // Upstream `get_mail_prize()`: confirm -> claim_all ONCE -> close.
                // `mail/claim_all_assets` stays on screen (greyed out) when the
                // box is empty, so it must never be tapped again.
                Hit confirm = find(frame, id::kMailPrizeConfirm);
                if (confirm.found) {
                    mail_idle_ticks = 0;
                    return tapStep("MAIL_CLAIM", id::kMailPrizeConfirm,
                                   confirm.match.tap_x, confirm.match.tap_y, 800,
                                   "confirm the mail reward");
                }
                if (!mail_claim_tapped) {
                    Hit claim = find(frame, id::kMailClaimAll);
                    if (claim.found) {
                        mail_claim_tapped = true;
                        mail_idle_ticks = 0;
                        return tapStep("MAIL_CLAIM", id::kMailClaimAll,
                                       claim.match.tap_x, claim.match.tap_y, 1500,
                                       "claim all mail rewards (once)");
                    }
                }
                Hit close = find(frame, id::kMailClose);
                if (close.found) {
                    stage = kRewardSeason;
                    // Closing returns to the tab the box was opened from. When
                    // this run forced `Window` first (normal path) the latch
                    // stays set; when the run started with the box already open
                    // (`window_tab_confirmed == false`) `kRewardSeason` taps
                    // `home/window_assets` once before the Season anchor.
                    season_wait_ticks = 0;
                    return tapStep("MAIL_CLAIM", id::kMailClose, close.match.tap_x,
                                   close.match.tap_y, 900, "close the mail box");
                }
                if (++mail_idle_ticks >= 3) {
                    // Already closed (or nothing matched): never spin on the
                    // greyed-out claim button.
                    stage = kRewardSeason;
                    return waitStep("MAIL_CLAIM", 300,
                                    "mail box is empty/closed; continuing");
                }
                return waitStep("MAIL_CLAIM", 500, "waiting for the mail buttons");
            }
            case kRewardSeason: {
                if (!config.claim_mission_reward && !config.claim_pass_reward) {
                    return doneStep("rewards complete (pass rewards disabled)");
                }
                if (passPageVisible(frame)) {
                    stage = kRewardPass;
                    season_wait_ticks = 0;
                    return runRewards(frame);
                }
                // The `Window` tab cannot be proven from the nav bar: all six
                // top-level tabs show `window_assets` + `mail_assets`, and only
                // `Window` renders the Season banner at `(1046, 191)`. That was
                // the live-phone bug (the fixed banner tap ran on `Sinners` /
                // `Drive` / `Theater` and hit empty space). So `Window` is
                // *forced*, never inferred: tap `home/window_assets` once — the
                // same call upstream `back_init_menu.py:42` makes — then use the
                // fixed banner coordinate. On `Window` the tap is a no-op.
                // When the nav bar is absent (mail box still animating, or a new
                // batch task started mid-flow) walk the shared lobby recovery,
                // which re-proves the shell before the next tap.
                if (!window_tab_confirmed) {
                    Hit win = probe(frame, id::kWindow, SearchWindow::Normal);
                    if (win.found) {
                        window_tab_confirmed = true;
                        return tapStep("OPEN_WINDOW", id::kWindow, win.match.tap_x,
                                       win.match.tap_y, 900,
                                       "switch to the 1st top-level tab (Window)");
                    }
                    if (atLobby(frame)) {
                        // Same low-score sprite fallback as `kRewardLobby`.
                        int x = 0;
                        int y = 0;
                        windowTabPoint(frame, x, y);
                        window_tab_confirmed = true;
                        return tapStep("OPEN_WINDOW", id::kWindow, x, y, 900,
                                       "switch to the 1st top-level tab (Window, "
                                       "fixed nav point)");
                    }
                    if (season_tap_count > 0 && ++season_wait_ticks <= 4) {
                        return waitStep("OPEN_SEASON", 400,
                                        "waiting for the lobby to settle");
                    }
                    return backToLobby(frame, "BACK_TO_LOBBY");
                }
                const AnchorDef season_def = anchors.anchorById(id::kSeason);
                const bool lobby_visible =
                    atLobby(frame) ||
                    (window_tab_confirmed &&
                     probe(frame, id::kMail, SearchWindow::Normal).found);
                if (lobby_visible && season_tap_count < 4) {
                    int x = 0;
                    int y = 0;
                    seasonAnchorPoint(season_def, frame, x, y);
                    ++season_tap_count;
                    season_wait_ticks = 0;
                    // Stay in `kRewardSeason` until the pass page actually renders
                    // (matching upstream `get_prize.get_pass_prize` loop).
                    return tapStep("OPEN_SEASON", id::kSeason, x, y, 1500,
                                   "open the battle pass (fixed season anchor)");
                }
                // Fallback for a build whose Season banner still matches.
                if (season_tap_count < 4) {
                    Hit season = find(frame, id::kSeason);
                    if (season.found) {
                        ++season_tap_count;
                        season_wait_ticks = 0;
                        return tapStep("OPEN_SEASON", id::kSeason,
                                       season.match.tap_x, season.match.tap_y,
                                       1500, "open the battle pass");
                    }
                }
                if (season_tap_count > 0 && ++season_wait_ticks <= 6) {
                    // Two banner taps that produced no pass page mean the tab
                    // latch is stale (the user moved tabs, or the tap landed
                    // during an animation): re-tap `home/window_assets` first.
                    if (season_wait_ticks == 3 && season_tap_count >= 2) {
                        window_tab_confirmed = false;
                    }
                    return waitStep("OPEN_SEASON", 500,
                                    "waiting for the battle pass to open");
                }
                if (season_tap_count >= 4) {
                    return finishRewards(frame);
                }
                return backToLobby(frame, "BACK_TO_LOBBY");
            }
            case kRewardPass: {
                if (!passPageVisible(frame)) {
                    // NEVER claim coins here. No mission tab is proven to be
                    // selected, so a coin tap would claim the *previous* tab's
                    // rewards under this tab's name - the live-phone log
                    // (12:22:17-12:22:24) claimed five Daily coins, then tapped
                    // the Daily tab and claimed the same five again. The sweep
                    // below claims only after the tab has been selected.
                    //
                    // The interactive pass screen closed itself (a claimed row
                    // animation, or a tap that landed on the ✕). Upstream's
                    // `get_pass_prize` re-opens the mission page and carries on;
                    // skipping straight to the reward track would silently drop
                    // the remaining tabs, so re-enter `kRewardSeason` while the
                    // mission sweep still has work left.
                    const bool sweep_pending =
                        config.claim_mission_reward && pass_tab_step < 3 &&
                        pass_page_reopens < 2 && season_tap_count < 4;
                    if (atLobby(frame) &&
                        (sweep_pending || season_tap_count < 4)) {
                        stage = kRewardSeason;
                        pass_page_lost = true;
                        // The pass page closed back to the lobby: the tab is no
                        // longer proven, so the Season rung re-taps
                        // `home/window_assets` before the fixed banner spot.
                        window_tab_confirmed = false;
                        return waitStep("OPEN_SEASON", 300,
                                        "returned to lobby; retrying battle pass");
                    }
                    if (++pass_open_wait_ticks <= 6) {
                        return waitStep("OPEN_PASS_WAIT", 400,
                                        "waiting for the battle pass screen");
                    }
                    stage = kRewardBack;
                    return finishRewards(frame);
                }
                pass_open_wait_ticks = 0;
                // A re-opened pass page gets a bounded tail of the sweep budget
                // (never a fresh one), so a page that keeps closing itself can
                // not turn the Season rung into an infinite re-entry loop.
                if (pass_page_lost) {
                    pass_page_lost = false;
                    ++pass_page_reopens;
                    pass_sweep_ticks =
                        std::min(pass_sweep_ticks, kPassSweepTickBudget - 6);
                    // A fresh page gets one more chance to show the mission
                    // button (bounded per entry, and re-entry itself is capped
                    // by `pass_page_reopens < 2`).
                    pass_missions_probe_ticks = 0;
                    beginPassTab();
                }

                if (config.claim_mission_reward) {
                    // 1) open the mission page and wait until mission tabs render
                    // (upstream `get_prize.py:65-68`). The mission-page probe is
                    // TTL-bounded: `pass/pass_missions_assets` stays on screen
                    // (like every status sprite), so an unbounded ladder would
                    // re-tap it forever once the click is swallowed.
                    if (!passMissionTabsVisible(frame) &&
                        pass_missions_taps < 3 && pass_missions_probe_ticks < 3) {
                        ++pass_missions_probe_ticks;
                        Hit missions =
                            probe(frame, id::kPassMissions, SearchWindow::Normal);
                        if (missions.found) {
                            pass_missions_opened = true;
                            ++pass_missions_taps;
                            return tapStep("OPEN_MISSIONS", id::kPassMissions,
                                           missions.match.tap_x,
                                           missions.match.tap_y, 900,
                                           "open the pass missions");
                        }
                        if (pass_missions_taps > 0 &&
                            !probe(frame, id::kPassBattlePass, SearchWindow::Normal).found &&
                            !probe(frame, id::kPassClaimAll, SearchWindow::Normal).found &&
                            ++pass_open_wait_ticks <= 3) {
                            return waitStep("OPEN_MISSIONS", 400,
                                            "waiting for the pass mission tabs");
                        }
                    }

                    // 2) sweep Daily -> Weekly -> Seasonal, exactly like
                    // upstream `get_prize.get_pass_prize`'s per-tab loop:
                    //
                    //   * red-dot gate: no unclaimed dot on the tab badge ->
                    //     skip the tab WITHOUT tapping it or its coins,
                    //   * otherwise SELECT the tab first (Daily is the default
                    //     tab, but tapping it once is upstream's own order and
                    //     proves the selection), then claim its coins ONCE,
                    //   * advance monotonically: a tab can never be visited a
                    //     second time in one sweep.
                    //
                    // The coin budget + the sweep cap are the hard anti-loop
                    // guarantees: a persistent `pass/pass_coin` can never keep
                    // the pipeline on one tab.
                    static const struct {
                        const char* primary;
                        const char* alternate;
                        const char* name;
                    } kTabs[3] = {
                        {id::kPassDaily, id::kPassDaily2, "daily"},
                        {id::kPassWeekly, id::kPassWeekly2, "weekly"},
                        {id::kPassSeasonal, id::kPassSeasonal2, "seasonal"},
                    };
                    while (pass_tab_step < 3 && passMissionTabsVisible(frame) &&
                           pass_sweep_ticks < kPassSweepTickBudget) {
                        const auto& tab = kTabs[pass_tab_step];
                        const std::string tab_name = tab.name;
                        ++pass_sweep_ticks;

                        if (pass_tab_probes == 0) {
                            // Red-dot gating (upstream `get_prize.py:66-78`):
                            // skip a tab whose badge ROI has no unclaimed dot.
                            // Only real pixels can be measured; the scripted
                            // host screens keep sweeping every tab.
                            if (anchor_source == nullptr && frame.valid() &&
                                !passTabHasRedDot(frame, pass_tab_step)) {
                                beginPassTab();
                                ++pass_tab_step;
                                continue;
                            }
                            // SELECT the tab before claiming anything. Claiming
                            // first (the old order) tapped the previous tab's
                            // coins under this tab's name - the live-phone log
                            // showed Weekly coins claimed while Daily was still
                            // displayed.
                            Hit open = probe(frame, tab.primary,
                                             SearchWindow::Normal);
                            if (!open.found) {
                                open = probe(frame, tab.alternate,
                                             SearchWindow::Normal);
                            }
                            if (open.found) {
                                // A freshly opened tab gets its own coin budget
                                // (upstream claims every coin once per tab).
                                beginPassTab();
                                pass_tab_probes = 1;
                                return tapStep("PASS_TAB", open.anchor.id,
                                               open.match.tap_x,
                                               open.match.tap_y, 900,
                                               std::string("open the ") + tab.name +
                                                   " mission tab");
                            }
                            // The tab sprite is not rendered (yet): waiting is
                            // fine, claiming is not. Bounded, then skip the tab.
                            if (++pass_tab_open_misses >=
                                kPassTabOpenMissBudget) {
                                beginPassTab();
                                ++pass_tab_step;
                                continue;
                            }
                            return waitStep("PASS_TAB", 400,
                                            std::string("waiting for the ") +
                                                tab.name + " mission tab");
                        }

                        // The tab is selected: claim its coins ONCE (bounded).
                        TaskStep coin_step;
                        const int coin_budget =
                            pass_tab_step == 2 ? kPassSeasonalCoinTapBudget
                                               : kPassCoinTapBudget;
                        if (tryClaimPassCoins(frame, tab_name, coin_step,
                                              coin_budget)) {
                            return coin_step;
                        }
                        // Seasonal page 1 is done: swipe up one card page and
                        // claim page 2 (upstream `_scroll_pass_missions`,
                        // `1000*s, 1200*s` by `-870*s`). The tapped-spot list is
                        // kept, so a swipe that did not move the page can never
                        // re-tap a coin.
                        if (pass_tab_step == 2 && !pass_seasonal_page2_done) {
                            pass_seasonal_page2_done = true;
                            // Only on real pixels: the scripted host tests cover
                            // the plain tab sweep on flat frames.
                            if (anchor_source == nullptr && frame.valid()) {
                                const int fh = frame.height > 0 ? frame.height : 720;
                                const float s = static_cast<float>(fh) / 1440.0f;
                                const int x = static_cast<int>(std::lround(1000.0 * s));
                                const int y = static_cast<int>(std::lround(1200.0 * s));
                                const int dy = static_cast<int>(std::lround(-870.0 * s));
                                return swipeStep("PASS_SEASONAL_PAGE2", x, y, x,
                                                 std::clamp(y + dy, 10, fh - 10), 900,
                                                 "swipe to the seasonal pass page 2",
                                                 500);
                            }
                        }
                        // No (more) reward on this tab: move on. Upstream reaches
                        // the same point when the badge dot disappears.
                        beginPassTab();
                        ++pass_tab_step;
                    }
                    // The budget is spent: finish this tab and continue with the
                    // reward track instead of spinning on the same screen.
                    if (pass_tab_step < 3) pass_tab_step = 3;
                } else {
                    pass_tab_step = 3;
                }

                // 3) missions done (or disabled): open the battle pass track.
                if (!config.claim_pass_reward) {
                    return finishRewards(frame);
                }
                stage = kRewardPassClaim;
                return passClaimStage(frame);
            }
            case kRewardPassClaim: {
                return passClaimStage(frame);
            }
            case kRewardBack:
            default:
                return finishRewards(frame);
        }
    }

    /// Upstream's battle-pass reward rung: open `pass/battle_pass_assets`
    /// (bounded), tap `pass/claim_all_assets` at most ONCE, accept any
    /// `base/only_option_assets` / `rewards_acquired` confirm popup, and after
    /// three empty checks walk back to the lobby. The reward track keeps a
    /// greyed-out `claim_all_assets` on screen forever, so "the button is
    /// visible" can never be the loop condition.
    TaskStep passClaimStage(const FrameView& frame) {
        if ((battle_pass_opened || pass_claim_all_tapped) && atLobby(frame)) {
            stage = kRewardBack;
            return finishRewards(frame);
        }
        // 0) A confirmation popup (`base/only_option_assets`) can appear over
        // the reward track; accept it once. Clam: the button is a small plate
        // in the middle of the screen and must never be found full-frame.
        Hit only_option = probe(frame, id::kOnlyOption, SearchWindow::Clam);
        if (only_option.found && !pass_confirm_tapped) {
            pass_confirm_tapped = true;
            pass_claim_checks = 0;
            return tapStep("CLAIM_PASS_CONFIRM", id::kOnlyOption,
                           only_option.match.tap_x, only_option.match.tap_y, 900,
                           "confirm the pass reward popup");
        }
        // 1) `pass/battle_pass_assets` is the reward track tab: open it with a
        // bounded probe budget (three ticks, then move on regardless).
        if (!battle_pass_opened && battle_pass_probes < kBattlePassProbeBudget) {
            Hit battle_pass =
                probe(frame, id::kPassBattlePass, SearchWindow::Normal);
            if (battle_pass.found) {
                battle_pass_opened = true;
                return tapStep("OPEN_PASS", id::kPassBattlePass,
                               battle_pass.match.tap_x, battle_pass.match.tap_y, 900,
                               "open the battle pass rewards");
            }
            // If `claim_all_assets` is already visible, we are on the track.
            if (!find(frame, id::kPassClaimAll, 0.72f).found &&
                !find(frame, id::kMirrorRewardAcquired).found) {
                ++battle_pass_probes;
                if (battle_pass_probes < kBattlePassProbeBudget) {
                    return waitStep("OPEN_PASS", 400,
                                    "waiting for the battle pass tab");
                }
            }
            // Bounded: stop probing and let the claim checks below exit.
            battle_pass_opened = true;
        }
        // 2) confirm `rewards_acquired` (upstream probes it with `normal`).
        Hit acquired = probe(frame, id::kMirrorRewardAcquired,
                             SearchWindow::Normal);
        if (acquired.found) {
            stage = kRewardBack;
            return tapStep("CLAIM_PASS_CONFIRM", id::kMirrorRewardAcquired,
                           acquired.match.tap_x, acquired.match.tap_y, 800,
                           "confirm the pass rewards");
        }
        // 3) claim all exactly once.
        Hit claim = find(frame, id::kPassClaimAll, 0.72f);
        if (claim.found && !pass_claim_all_tapped) {
            pass_claim_all_tapped = true;
            pass_claim_checks = 0;
            return tapStep("CLAIM_PASS", id::kPassClaimAll, claim.match.tap_x,
                           claim.match.tap_y, 1200, "claim all pass rewards");
        }
        // 4) No claimable reward (or the confirmation was dismissed): after
        // three checks the reward flow is over and the run exits to the lobby.
        if (++pass_claim_checks >= kPassClaimCheckBudget) {
            stage = kRewardBack;
            return finishRewards(frame);
        }
        return waitStep("CLAIM_PASS", 500,
                        "waiting for the pass reward confirmation");
    }

    // ---- mirror dungeon -------------------------------------------------

    /// Drops every per-visit reward latch. `clear_latch` is false on a frame
    /// that merely has no reward furniture yet: a short transition between the
    /// settlement page and its popup must not forget that the end-of-run flow
    /// was already entered (that latch is what lets a confirm-only popup
    /// complete). The shop short-circuit does clear it: Shop Enhance draws
    /// reward-shaped checkmarks.
    void resetMirrorRewardVisit(bool clear_latch) {
        mirror_reward_stage = 0;
        mirror_reward_confirm_taps = 0;
        mirror_reward_acquired_taps = 0;
        mirror_reward_finish_taps = 0;
        mirror_reward_claim_taps = 0;
        mirror_reward_claim_at_ms = 0;
        if (clear_latch) reward_clear_latched = false;
    }

    /// Reward claiming rung of `Mirror.run()` (upstream `mirror.py:560-710`).
    ///
    /// 1:1 upstream ladder, in order:
    ///   battle_finish_confirm -> rewards_acquired -> claim_rewards_confirm
    ///   (0.75 threshold, 5 s retry, <= 3 taps) -> failed-run confirm / forfeit
    ///   -> weekly-bonus deselection -> claim_rewards (bounded: tapping it again
    ///   while its dialog is open is what spun the live run forever) ->
    ///   use_enkephalin.
    ///
    /// `battle_statistics_assets` / `complete_mirror_100%_assets` are page
    /// *presence* predicates only, and `clear_assets` is a static "CLEAR" badge
    /// upstream never taps (`mirror.py:573-580`). The run is counted only once
    /// the reward page has left the screen.
    bool handleMirrorRewards(const FrameView& frame, TaskStep& step) {
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;
        const int64_t now = nowMs();

        // A shop Enhance / Sort panel owns the frame. Shop Enhance shows
        // `claim_rewards_confirm_assets`-shaped checkmarks plus fixed-ROI
        // `power_up_assets` / `sort_button_assets`; keep this short-circuit
        // strictly to fixed-ROI Clam anchors (never full-frame keyword crops,
        // which can false-match gained E.G.O gift icons on the reward screen).
        // A latched shop visit is never interrupted by the reward ladder either:
        // the shop FSM owns its own dialogs.
        if (shop_controller.visitActive() ||
            probe(frame, id::kMirrorShopPowerUp, SearchWindow::Clam).found ||
            probe(frame, id::kMirrorShopSort, SearchWindow::Clam).found) {
            resetMirrorRewardVisit(/*clear_latch=*/true);
            return false;
        }

        // Page predicates; NEVER tap points. Strictly Clam (not `findWide`):
        // every one of these is a small plate/icon that false-matches the Shop
        // art under Normal/Aggressive.
        const bool stats_visible =
            probe(frame, id::kMirrorRewardStats, SearchWindow::Clam).found;
        const bool complete_visible =
            probe(frame, id::kMirrorRewardComplete, SearchWindow::Clam).found;

        Hit clear = probe(frame, id::kMirrorRewardClear, SearchWindow::Clam);
        Hit claim = probe(frame, id::kMirrorRewardClaim, SearchWindow::Clam);
        // Upstream `mirror.py:586` uses the 0.75 bar for this one: the popup's
        // checkmark is partly transparent, and the manifest's 0.80 never matched
        // it on the live phone (12-14 00:05:31-51: 20+ claim taps, no confirm).
        Hit confirm = probe(frame, id::kMirrorRewardClaimConfirm,
                            SearchWindow::Clam, kMirrorRewardConfirmThreshold);
        Hit acquired =
            probe(frame, id::kMirrorRewardAcquired, SearchWindow::Clam);
        // The battle result dialog (`mirror.py:581`). It shares the checkmark
        // glyph with `mirror_failed_confirm_assets`, so it MUST be probed first.
        Hit battle_finish = probe(frame, id::kCombatFinishConfirm, SearchWindow::Clam);
        Hit use_enk =
            probe(frame, id::kMirrorRewardUseEnkephalin, SearchWindow::Clam);
        Hit forfeit = probe(frame, id::kMirrorRewardForfeit, SearchWindow::Clam);
        Hit failed_confirm =
            probe(frame, id::kMirrorFailedConfirm, SearchWindow::Clam);
        Hit infinity_close =
            probe(frame, id::kMirrorInfinityClose, SearchWindow::Clam);
        const bool infinity_notice =
            probe(frame, id::kMirrorInfinity, SearchWindow::Clam).found;
        std::vector<AnchorMatch> weeklies =
            matchAll(frame, id::kMirrorWeeklyBonuses, 60);
        // Upstream `bonuses.pop(-1)` on a left-to-right list: tap rightmost
        // first when deselecting, leftmost first when keeping only one.
        std::sort(weeklies.begin(), weeklies.end(),
                  [](const AnchorMatch& a, const AnchorMatch& b) {
                      if (a.tap_x != b.tap_x) return a.tap_x < b.tap_x;
                      return a.tap_y < b.tap_y;
                  });

        // The run limit: `save_rewards` + hard mode caps the batch at one run.
        int limit = config.infinite_dungeons ? std::numeric_limits<int>::max()
                                             : std::max(1, config.mirror_count);
        if (config.save_rewards && hard_reward_eligible) limit = 1;

        // Real reward-page furniture only. Bare `claim` / `confirm` /
        // `acquired` matches (or a stray weekly-bonus card) are NOT enough on
        // an uncommitted frame (Shop Enhance shows similar checkmarks), EXCEPT
        // once real furniture has latched `reward_clear_latched` so a follow-up
        // `rewards_acquired` / `use_enkephalin` popup still completes even if
        // the left-side stats/clear backdrop fades behind the modal.
        const bool has_furniture =
            stats_visible || complete_visible || clear.found ||
            failed_confirm.found ||
            (infinity_close.found && infinity_notice);
        if (has_furniture) {
            reward_clear_latched = true;
        }
        const bool reward_active =
            has_furniture ||
            (reward_clear_latched &&
             (acquired.found || confirm.found || claim.found || use_enk.found));

        if (!reward_active) {
            resetMirrorRewardVisit(/*clear_latch=*/false);
            // Claimed and the reward page is gone: count the run exactly once,
            // then either finish the task or restart the per-run latches for
            // the next mirror run.
            if (reward_claimed_latched &&
                (atLobby(frame) ||
                 probe(frame, id::kDrive, SearchWindow::Normal).found)) {
                reward_claimed_latched = false;
                reward_clear_latched = false;
                ++completed;
                if (completed >= limit) {
                    step = doneStep("mirror dungeon complete (" +
                                    std::to_string(completed) + " run(s))");
                    return true;
                }
                resetMirrorRunState();
                step = waitStep("MIRROR_REWARD", 400,
                                "mirror run complete; starting the next run");
                step.anchor = id::kMirrorRewardAcquired;
                step.matched = true;
                return true;
            }
            return false;
        }

        // Upstream `mirror.py:561-575`: a run that did not reach 100% is a
        // "failed" run (unless floor-3 exit is the intentional stop).
        const bool failed_run =
            !complete_visible && !clear.found && !config.floor_3_exit;
        // The same checkmark is drawn on a victory and on a defeat: only the
        // settlement backdrop tells them apart. A `clear` / 100% page is never
        // a defeat dialog.
        const bool defeat_context = !complete_visible && !clear.found;

        // (0) Battle result dialog (`mirror.py:581`). It is the FIRST upstream
        //     rung, ahead of `rewards_acquired` / `claim_rewards_confirm` /
        //     the failed-run confirm. Checking `mirror_failed_confirm_assets`
        //     first let it steal the victory result checkmark (live 12-14
        //     00:05:29) and left the result dialog half-open over the reward
        //     page, where `claim_rewards_assets` was tapped underneath it in an
        //     endless loop.
        if (battle_finish.found) {
            if (mirror_reward_finish_taps < kMirrorRewardFinishTapCap) {
                ++mirror_reward_finish_taps;
                step = tapStep("MIRROR_REWARD", id::kCombatFinishConfirm,
                               battle_finish.match.tap_x,
                               battle_finish.match.tap_y, 700,
                               "confirm the battle result");
                return true;
            }
            step = waitStep("MIRROR_REWARD", 500,
                            "battle result confirm is not responding; waiting");
            step.anchor = id::kCombatFinishConfirm;
            return true;
        }

        // (1) The "rewards acquired" acknowledgement. It is the moment the run
        //     is claimed; the page then closes on its own (`clear_assets` is a
        //     static badge, never a button).
        if (acquired.found) {
            reward_claimed_latched = true;
            mirror_reward_stage = 4;
            if (mirror_reward_acquired_taps < 2) {
                ++mirror_reward_acquired_taps;
                step = tapStep("MIRROR_REWARD", id::kMirrorRewardAcquired,
                               acquired.match.tap_x, acquired.match.tap_y, 700,
                               "acknowledge the acquired rewards");
                return true;
            }
            step = waitStep("MIRROR_REWARD", 400,
                            "waiting for the reward page to close");
            step.anchor = id::kMirrorRewardAcquired;
            step.matched = true;
            return true;
        }

        // (2) A failed run's own dialog. Upstream only taps it inside the
        //     failed-run branch (`mirror.py:284-288`): never on a 100% clear.
        if (failed_confirm.found && defeat_context) {
            reward_claimed_latched = true;
            mirror_reward_stage = 0;
            step = tapStep("MIRROR_REWARD", id::kMirrorFailedConfirm,
                           failed_confirm.match.tap_x, failed_confirm.match.tap_y,
                           700, "confirm the failed mirror run");
            return true;
        }

        // (3) Confirm plate: 5 s retry delay while it stays on screen, and at
        //     most 3 taps per reward visit so it can never oscillate forever.
        if (confirm.found) {
            // `claim_rewards_confirm_assets` is the claim dialog's own button.
            // Live 12-21 00:48: the reward page never exposed
            // `rewards_acquired_assets` (only claim -> use_enkephalin ->
            // confirm -> renew), so this latch stayed false, `completed` never
            // advanced, and the next run skipped its in-dungeon team formation.
            reward_claimed_latched = true;
            if (mirror_reward_confirm_taps >= 3) {
                // Not a matched wait: a confirm that never answers must let the
                // stall watchdog take over instead of spinning here forever.
                step = waitStep("MIRROR_REWARD", 1000,
                                "mirror reward confirm is not responding; waiting");
                step.anchor = id::kMirrorRewardClaimConfirm;
                return true;
            }
            if (mirror_reward_stage != 3) {
                mirror_reward_stage = 3;
                mirror_reward_retry_at_ms = now + kClaimRetryDelayMs;
                ++mirror_reward_confirm_taps;
                step = tapStep("MIRROR_REWARD", id::kMirrorRewardClaimConfirm,
                               confirm.match.tap_x, confirm.match.tap_y, 900,
                               "confirm the mirror rewards");
                return true;
            }
            const int64_t remaining = mirror_reward_retry_at_ms - now;
            if (remaining > 0) {
                step = waitStep(
                    "MIRROR_REWARD",
                    static_cast<int>(std::min<int64_t>(remaining, 1000)),
                    "mirror reward confirm still visible; retrying shortly");
                step.anchor = id::kMirrorRewardClaimConfirm;
                step.matched = true;
                return true;
            }
            mirror_reward_retry_at_ms = now + kClaimRetryDelayMs;
            ++mirror_reward_confirm_taps;
            step = tapStep("MIRROR_REWARD", id::kMirrorRewardClaimConfirm,
                           confirm.match.tap_x, confirm.match.tap_y, 900,
                           "retry the mirror reward confirm");
            return true;
        }

        // (4) Weekly bonus cards. `no_weekly_bonuses` deselects every card
        //     (rightmost first); `hard_mirror_single_bonuses` keeps only the
        //     leftmost one. NEVER tap `claim_forfeit_assets` from here.
        if (!weeklies.empty()) {
            if (config.no_weekly_bonuses) {
                const AnchorMatch& rightmost = weeklies.back();
                mirror_reward_stage = 2;
                step = tapStep("MIRROR_REWARD", id::kMirrorWeeklyBonuses,
                               rightmost.tap_x, rightmost.tap_y, 900,
                               "deselect the weekly mirror bonus (no bonuses)");
                return true;
            }
            if (config.hard_mirror_single_bonuses && weeklies.size() > 1) {
                const AnchorMatch& rightmost = weeklies.back();
                mirror_reward_stage = 2;
                step = tapStep("MIRROR_REWARD", id::kMirrorWeeklyBonuses,
                               rightmost.tap_x, rightmost.tap_y, 900,
                               "deselect one weekly bonus (single-bonus mode)");
                return true;
            }
        }

        // `claim_rewards_assets` stays visible behind its own dialog (the dim
        // overlay keeps the template score high), so it may only be tapped on a
        // budget: first time, then at most one retry per 5 s, never more than
        // kMirrorRewardClaimTapCap per visit. When the budget is spent the
        // ladder falls through to the dialog's own buttons below instead of
        // re-tapping the same button forever (live 12-14 00:05:31-51).
        const bool claim_tap_due =
            claim.found &&
            mirror_reward_claim_taps < kMirrorRewardClaimTapCap &&
            (mirror_reward_claim_taps == 0 ||
             now - mirror_reward_claim_at_ms >= kClaimRetryDelayMs);

        // (5) `save_rewards` + hard: keep the rewards by paying enkephalin.
        if (!failed_run && config.save_rewards && hard_reward_eligible) {
            if (use_enk.found) {
                reward_claimed_latched = true;
                const int x = static_cast<int>(std::lround(
                    static_cast<double>(use_enk.match.tap_x) - 300.0 * s));
                mirror_reward_stage = 0;
                step = tapStep("MIRROR_REWARD", id::kMirrorRewardUseEnkephalin, x,
                               use_enk.match.tap_y, 900,
                               "keep the rewards: pay enkephalin at the reward B");
                return true;
            }
            if (claim_tap_due) {
                ++mirror_reward_claim_taps;
                mirror_reward_claim_at_ms = now;
                mirror_reward_stage = 1;
                step = tapStep("MIRROR_REWARD", id::kMirrorRewardClaim,
                               claim.match.tap_x, claim.match.tap_y, 900,
                               "open the mirror reward list");
                return true;
            }
        }

        // (6) Claim the reward list (bounded per claim dialog, see above).
        if (claim_tap_due) {
            reward_claimed_latched = true;
            ++mirror_reward_claim_taps;
            mirror_reward_claim_at_ms = now;
            mirror_reward_stage = 1;
            step = tapStep("MIRROR_REWARD", id::kMirrorRewardClaim,
                           claim.match.tap_x, claim.match.tap_y, 900,
                           "claim the mirror rewards");
            return true;
        }

        // (7) Plain use-enkephalin (a run that is not saving rewards) — and the
        //     right-hand button of the claim dialog opened in (6).
        if (use_enk.found) {
            reward_claimed_latched = true;
            mirror_reward_stage = 0;
            step = tapStep("MIRROR_REWARD", id::kMirrorRewardUseEnkephalin,
                           use_enk.match.tap_x, use_enk.match.tap_y, 900,
                           "use enkephalin to continue the mirror run");
            return true;
        }

        // (7b) `claim_forfeit_assets` is the left-hand button of that same
        //      dialog: upstream taps it right after the claim tap on a failed
        //      run (`mirror.py:601-606`). Never before the claim that opens it.
        if (forfeit.found && failed_run &&
            (mirror_reward_claim_taps > 0 || !claim.found)) {
            reward_claimed_latched = true;
            mirror_reward_stage = 0;
            step = tapStep("MIRROR_REWARD", id::kMirrorRewardForfeit,
                           forfeit.match.tap_x, forfeit.match.tap_y, 900,
                           "forfeit the failed mirror run");
            return true;
        }

        if (infinity_close.found) {
            step = tapStep("MIRROR_REWARD", id::kMirrorInfinityClose,
                           infinity_close.match.tap_x,
                           infinity_close.match.tap_y, 700,
                           "close the infinity-mirror notice");
            return true;
        }

        // (8) Claimed, but the static "CLEAR" badge / stats art is still on
        //     screen: wait for the page to close. NEVER tap `clear_assets`.
        if (reward_claimed_latched && clear.found) {
            step = waitStep("MIRROR_REWARD", 500,
                            "waiting for the reward page to close");
            step.anchor = id::kMirrorRewardClear;
            step.matched = true;
            return true;
        }

        // The reward page owns this frame (furniture / latched visit) but
        // nothing actionable matched yet: hold it so the map / combat rungs
        // can never act underneath a settlement popup. Not a matched wait, so
        // a page that truly stops advancing falls through to the stall ladder.
        if (reward_active) {
            step = waitStep("MIRROR_REWARD", 400,
                            "mirror reward page settling");
            return true;
        }
        return false;
    }

    /// Port of `tasks/mirror/get_floor.py`: the settings panel's progress bar
    /// paints a red CLEAR stamp on every cleared floor, so
    /// `floor = red_regions + 1`. The band is `FLOOR_BAND_ROI` (760,495,1100,95)
    /// at 2560x1440, scaled by `h / 1440`; each stamp needs ~300 px of red.
    ///
    /// Only frames with real RGBA data can be measured; the host CTest runs on a
    /// scripted source (no pixels), where `findRedRegions` yields nothing and the
    /// floor stays unknown instead of inventing one.
    int detectMirrorFloor(const FrameView& frame) const {
        if (!frame.valid()) return 0;
        const float s = static_cast<float>(frame.height) / 1440.0f;
        const int rx = static_cast<int>(std::lround(kFloorBandX * s));
        const int ry = static_cast<int>(std::lround(kFloorBandY * s));
        const int rw = static_cast<int>(std::lround(kFloorBandW * s));
        const int rh = static_cast<int>(std::lround(kFloorBandH * s));
        const int min_area = std::max(
            12, static_cast<int>(std::lround(kFloorMinAreaBase * s * s)));
        const int min_dist = std::max(
            8, static_cast<int>(std::lround(kFloorMinDistBase * s)));
        const std::vector<ColorRegion> regions =
            findRedRegions(frame, rx, ry, rw, rh, 190, 60, 255, 255, min_area,
                           min_dist);
        return static_cast<int>(regions.size()) + 1;
    }

    /// `mirror.py:268-284` + `get_floor.py`: the settings panel's progress bar
    /// paints a red CLEAR stamp on every cleared floor, so
    /// `floor = red_regions + 1`. The probe is bounded:
    ///
    ///   * it is only reached from `handleMirrorMapPage()` after
    ///     `legend_assets` matched Clam, so combat / transition frames can never
    ///     open the map settings;
    ///   * the settings button is probed Clam too: the top-right corner also
    ///     holds `battle/setting_assets`, and a widened window tapped the wrong
    ///     gear during a battle transition;
    ///   * when `to_window_assets` is open the panel is *already* open, so the
    ///     band is measured on this frame and the panel closed with a blank tap;
    ///   * upstream ALWAYS clicks a blank point after the attempt; every exit
    ///     path here ends with that blank tap, so a half-opened panel is never
    ///     left covering the map (the live-phone stall).
    ///
    /// A panel that opens but yields no measurable stamp is marked
    /// `floor_detect_failed` for this floor; `resetMirrorRunState()` clears it.
    bool stepMirrorFloorDetect(const FrameView& frame, TaskStep& step,
                               const char* setting_anchor) {
        if (mirror_floor > 0 || floor_detect_failed) return false;

        // Step 0: open the panel. `to_window_assets` is ALSO part of the pack /
        // map page, so the measurement only starts after the settings button
        // was tapped, never from the page's ambient button.
        if (floor_detect_step == 0) {
            if (setting_anchor == nullptr) return false;
            Hit setting = probe(frame, setting_anchor, SearchWindow::Clam);
            if (setting.found) {
                floor_detect_step = 1;
                mirror_floor_setting_misses = 0;
                step = tapStep("MIRROR_FLOOR", id::kMirrorExitSetting,
                               setting.match.tap_x, setting.match.tap_y, 1000,
                               "open the floor settings panel");
                return true;
            }
            if (++mirror_floor_setting_misses >= 3) {
                mirror_floor_setting_misses = 0;
                floor_detect_failed = true;
            }
            // The map page itself continues (nodes / enter) even when the floor
            // panel cannot be found: only the probe gives up.
            return false;
        }

        // Step 1: wait for the panel (`to_window_assets` renders once it is).
        if (!probe(frame, id::kMirrorToWindow, SearchWindow::Clam, 0.75f).found) {
            if (++mirror_floor_setting_misses < 3) {
                step = waitStep("MIRROR_FLOOR", 800,
                                "waiting for the floor settings panel");
                return true;
            }
            mirror_floor_setting_misses = 0;
            floor_detect_step = 0;
            floor_detect_failed = true;
            // The tap may have opened a panel that does not match `to_window`:
            // close it before the map rung starts tapping underneath it.
            step = tapStep("MIRROR_FLOOR", "blank_corner", kBlankCornerX,
                           kBlankCornerY, 1000,
                           "floor settings unreadable; closing the panel");
            return true;
        }

        // Step 2: the panel is open: measure, close it, and give up on this
        // floor when the stamps cannot be read (never tap clear_floor, never
        // re-probe until a new floor).
        mirror_floor_setting_misses = 0;
        floor_detect_step = 0;
        const int measured = detectMirrorFloor(frame);
        if (measured > 0) {
            mirror_floor = measured;
            applyFloorTransition();
            step = tapStep("MIRROR_FLOOR", "blank_corner", kBlankCornerX,
                           kBlankCornerY, 1000,
                           "floor " + std::to_string(mirror_floor) +
                               " detected; closing the settings panel");
            return true;
        }
        floor_detect_failed = true;
        step = tapStep("MIRROR_FLOOR", "blank_corner", kBlankCornerX,
                       kBlankCornerY, 1000,
                       "floor unknown; closing the settings panel");
        return true;
    }

    /// `mirror.py:135-140` (`_enter_hard_mode_if_needed`) + the floor-1 reward
    /// eligibility latch.
    void applyFloorTransition() {
        const MirrorTeamConfig& team = activeMirrorTeam();
        const bool was_hard = hard_mode;
        if (team.normal_to_hard_floor > 0 &&
            mirror_floor >= team.normal_to_hard_floor) {
            hard_mode = true;
            if (mirror_floor == 1) hard_reward_eligible = true;
        }
        // Flipping difficulty mid-run must reload the hard theme-pack table
        // (upstream `config.py:673-680`: normal entries first, hard on top).
        if (hard_mode != was_hard) loadThemePacks(hard_mode);
    }

    /// Theme pack rung — 1:1 port of upstream `tasks/mirror/select_theme_pack.py`:
    ///   1) Sync Normal/Hard difficulty once (`switch_theme_pack_difficulty`):
    ///      inspect BOTH `normal_assets` / `hard_assets`, tap only on mismatch.
    ///      The target is the *mutable* `hard_mode`, which
    ///      `normal_to_hard_floor` can flip mid-run.
    ///   2) Detect all visible pack cards via `matchAll(theme_pack_features)`.
    ///   3) `floor_5_event_pack_mode`: on floor 5 "select" forces the leftmost
    ///      (event) pack, "skip" drops the leftmost before scoring.
    ///   4) Score each card's crop via RapidOCR against `theme_pack_list.json`
    ///      (both zh_cn and en tables + user weights), space-insensitively.
    ///   5) Refresh (`refresh_assets`) only while `ocr_scored &&
    ///      best_weight < preferred_thresholds && refresh budget left`
    ///      (upstream `refresh_times = 3`, so <= 4 taps). A missing refresh
    ///      button is waited for up to three frames before giving up. Any other
    ///      frame DRAGS the best pack card downward (`mouse_drag_down`: 0.4 s,
    ///      dy = +300*s at 1080p base, widening on retry). Five failed drags on
    ///      one page release the frame to `backToLobby()` so the stall watchdog
    ///      is never starved. NEVER tap a card / `theme_pack_setting_assets`.
    bool handleMirrorThemePack(const FrameView& frame, TaskStep& step) {
        // `theme_pack/feature_theme_pack_assets` is a 31x32 icon; strictly Clam
        // (full-frame `crop` searches false-match the map / shop art).
        Hit feature = probe(frame, id::kMirrorThemePack, SearchWindow::Clam);
        if (!feature.found) {
            if (theme_pack_difficulty_checked || theme_pack_tries > 0 ||
                theme_pack_drag_tries > 0) {
                theme_pack_difficulty_checked = false;
                theme_pack_tries = 0;
                theme_pack_drag_tries = 0;
                theme_pack_refresh_miss = 0;
            }
            pack_page_active = false;
            return false;
        }
        if (!pack_page_active) {
            // First frame of a pack page = the NEXT floor. The previous floor
            // was measured on the map (or the run just started, floor unknown),
            // so advance the known floor in place. Setting it to 0 here forced
            // a floor-settings re-probe after every node/floor.
            pack_page_active = true;
            if (mirror_floor > 0 && mirror_floor < 5) ++mirror_floor;
            applyFloorTransition();
            // Still verify the exact floor on the map page (`get_floor.py`)
            // once per floor, but never block the pack choice.
            floor_detect_failed = false;
            floor_detect_step = 0;
            mirror_floor_setting_misses = 0;
            theme_pack_refresh_miss = 0;
        }

        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        // Drag geometry is upstream's 1080p baseline; crops use the 1440p base.
        const float s = static_cast<float>(fh) / 1080.0f;
        const float crop_s = static_cast<float>(fh) / 1440.0f;

        // 1) Sync Normal <-> Hard toggle once per pack page. Upstream
        //    `get_theme_pack_difficulty()` probes the *small* difficulty labels
        //    (`normal_assets` = currently Normal, `hard_assets` = currently
        //    Hard) and only clicks when `current != target`.
        if (!theme_pack_difficulty_checked) {
            theme_pack_difficulty_checked = true;
            const Hit normal_btn = find(frame, id::kMirrorThemePackNormal);
            const Hit hard_btn = find(frame, id::kMirrorThemePackHard);
            if (normal_btn.found || hard_btn.found) {
                const bool current_hard = hard_btn.found && !normal_btn.found;
                const bool target_hard = hard_mode;
                if (current_hard != target_hard) {
                    const Hit& toggle = normal_btn.found ? normal_btn : hard_btn;
                    step = tapStep("MIRROR_THEME_PACK_DIFF", toggle.anchor.id,
                                   toggle.match.tap_x, toggle.match.tap_y, 2000,
                                   target_hard
                                       ? "switch theme pack difficulty: normal -> hard"
                                       : "switch theme pack difficulty: hard -> normal");
                    return true;
                }
            }
        }

        // 2) Locate all pack cards via `mirror/theme_pack/theme_pack_features`.
        //    `matchAll` reports base 1280x720 coordinates; convert the sprite
        //    centre to actual frame pixels before cropping / swiping (the live
        //    phone runs at 1080p+, where using base coords cropped the wrong
        //    card and dragged the wrong pixel).
        std::vector<AnchorMatch> packs =
            matchAll(frame, id::kMirrorThemePackFeatures);
        for (AnchorMatch& pack : packs) {
            const int cx = pack.match_x + kThemePackSpriteW / 2;
            const int cy = pack.match_y + kThemePackSpriteH / 2;
            pack.tap_x = std::clamp(
                static_cast<int>(std::lround(
                    static_cast<double>(cx) * static_cast<double>(fw) / 1280.0)),
                0, fw - 1);
            pack.tap_y = std::clamp(
                static_cast<int>(std::lround(
                    static_cast<double>(cy) * static_cast<double>(fh) / 720.0)),
                0, fh - 1);
        }
        std::sort(packs.begin(), packs.end(),
                  [](const AnchorMatch& a, const AnchorMatch& b) {
                      if (a.tap_x != b.tap_x) return a.tap_x < b.tap_x;
                      return a.tap_y < b.tap_y;
                  });

        // 2b) Floor-5 event pack: upstream `select_theme_pack.py:106-142`.
        bool force_leftmost_event_pack = false;
        if (mirror_floor == 5 && packs.size() > 1) {
            const std::string& mode = config.floor_5_event_pack_mode;
            if (mode == "select") {
                force_leftmost_event_pack = true;
            } else if (mode == "skip") {
                packs.erase(packs.begin());  // drop the leftmost (event) pack
            }
        }

        if (packs.empty()) {
            if (!config.theme_pack_fallback_drag) return false;
            // Safety net when the crop sprite didn't match: standard 3-pack
            // positions on 1280x720 (scaled to frame).
            static const float kFallbackX[3] = {0.28f, 0.50f, 0.72f};
            for (float fx : kFallbackX) {
                AnchorMatch m;
                m.matched = true;
                m.tap_x = static_cast<int>(std::lround(static_cast<float>(fw) * fx));
                m.tap_y = static_cast<int>(std::lround(static_cast<float>(fh) * 0.36f));
                packs.push_back(m);
            }
        }

        // 3) Score each card with RapidOCR using upstream's title crop, relative
        //    to the frame-pixel card centre: `[fx-250*cs, fy-70*cs, fx+70*cs,
        //    fy+480*cs]` with `cs = h/1440`.
        std::size_t best_idx = 0;
        int best_weight = unknown_theme_pack_weight;
        std::string best_name = "pack#1";
        bool ocr_scored = false;

        if (ocr != nullptr && ocr->available() && !theme_pack_prefs.empty()) {
            ocr_scored = true;
            best_weight = std::numeric_limits<int>::min();
            // Upstream `automation.py:544-556`: OCR text matching ignores case
            // AND spaces (Chinese/English pack names render with spaces).
            auto normalise = [](std::string text) {
                std::string out;
                out.reserve(text.size());
                for (char ch : text) {
                    const unsigned char c = static_cast<unsigned char>(ch);
                    if (std::isspace(c) != 0) continue;
                    out.push_back(static_cast<char>(std::tolower(c)));
                }
                return out;
            };
            for (std::size_t i = 0; i < packs.size(); ++i) {
                const int fx = std::clamp(packs[i].tap_x, 0, fw - 1);
                const int fy = std::clamp(packs[i].tap_y, 0, fh - 1);
                const int left = std::max(
                    0, fx - static_cast<int>(std::lround(250.0f * crop_s)));
                const int top = std::max(
                    0, fy - static_cast<int>(std::lround(70.0f * crop_s)));
                const int right = std::min(
                    fw, fx + static_cast<int>(std::lround(70.0f * crop_s)));
                const int bottom = std::min(
                    fh, fy + static_cast<int>(std::lround(480.0f * crop_s)));
                const int cw = std::max(1, right - left);
                const int ch = std::max(1, bottom - top);

                int card_weight = unknown_theme_pack_weight;
                std::string card_name = "unknown";
                const std::string json = ocr->runOcr(frame, left, top, cw, ch);
                const jsonlite::Value root = jsonlite::parse(json, nullptr);
                bool ok = false;
                int line_count = 0;
                std::string combined;
                if (const jsonlite::Value* ok_value = root.find("ok");
                    ok_value != nullptr && ok_value->isBool()) {
                    ok = ok_value->asBool(false);
                }
                if (const jsonlite::Value* lines = root.find("lines");
                    lines != nullptr && lines->isArray()) {
                    line_count = static_cast<int>(lines->size());
                    for (std::size_t li = 0; li < lines->size(); ++li) {
                        const jsonlite::Value* tv = lines->at(li).find("text");
                        if (tv == nullptr) continue;
                        if (!combined.empty()) combined += ' ';
                        combined += std::string(tv->asString());
                    }
                }
                // `ok == false` or zero lines is an *unscored* card (blurred /
                // mid-animation frame): keep its unknown weight so the refresh
                // path is preferred over dragging a card we never read.
                if (ok && line_count > 0) {
                    const std::string lowered = normalise(combined);
                    for (const auto& pref : theme_pack_prefs) {
                        const std::string kw = normalise(pref.first);
                        if (kw.size() < 2) continue;
                        if (lowered.find(kw) != std::string::npos) {
                            card_weight = pref.second;
                            card_name = pref.first;
                            break;
                        }
                    }
                }
                if (anchor_source == nullptr && sink != nullptr) {
                    std::string preview = combined;
                    if (preview.size() > 48) preview = preview.substr(0, 48) + "...";
                    sink->onLog(LogLevel::Info, "theme-pack",
                                "card#" + std::to_string(i + 1) + " roi=(" +
                                    std::to_string(left) + "," + std::to_string(top) +
                                    "," + std::to_string(cw) + "," +
                                    std::to_string(ch) + ") ok=" +
                                    (ok ? "1" : "0") + " lines=" +
                                    std::to_string(line_count) + " w=" +
                                    std::to_string(card_weight) + " text=\"" +
                                    preview + "\"");
                }
                if (card_weight > best_weight) {
                    best_weight = card_weight;
                    best_idx = i;
                    best_name = card_name;
                }
            }
        }

        if (force_leftmost_event_pack) {
            best_idx = 0;
            best_name = "event pack";
        }
        // NO OCR / no prefs: take the leftmost card (upstream's event-pack pick),
        // unless floor-5 "skip" already dropped it.
        if (!ocr_scored && !force_leftmost_event_pack) {
            best_idx = 0;
            best_name = "pack#1";
        }

        // 4) Choose. Upstream picks the max-weight card when it reaches
        //    `preferred_thresholds`; else it refreshes while it still can; once
        //    the refresh budget is spent it takes the best card it has ANYWAY.
        const bool over_threshold = ocr_scored && best_weight >= preferred_thresholds;
        // 4a) Refresh budget: `refresh_times = 3` -> at most 4 refresh taps.
        if (ocr_scored && !over_threshold && !force_leftmost_event_pack &&
            theme_pack_tries < 4) {
            Hit refresh = probe(frame, id::kMirrorThemePackRefresh,
                                SearchWindow::Normal);
            if (refresh.found) {
                theme_pack_refresh_miss = 0;
                ++theme_pack_tries;
                step = tapStep("MIRROR_THEME_PACK_REFRESH",
                               id::kMirrorThemePackRefresh, refresh.match.tap_x,
                               refresh.match.tap_y, 1600,
                               "refresh theme packs (best=" + best_name +
                                   " w=" + std::to_string(best_weight) + " < " +
                                   std::to_string(preferred_thresholds) + ")");
                return true;
            }
            // The refresh button can be hidden by its own spin animation. Wait
            // up to three frames before concluding refresh is unavailable
            // (dragging an unscored card on the first frame is the bug).
            if (++theme_pack_refresh_miss < 3) {
                step = waitStep("MIRROR_THEME_PACK_REFRESH", 500,
                                "waiting for the theme-pack refresh button");
                step.anchor = id::kMirrorThemePackFeatures;
                step.matched = true;
                return true;
            }
            theme_pack_refresh_miss = 0;
            theme_pack_tries = 4;  // refresh unavailable: drag what we have
        }

        // 5) Drag the chosen pack card downward. Upstream `_drag_select_pack()`
        //    calls `mouse_drag_down(pack[0], pack[1])`, i.e. a 0.4 s drag straight
        //    down from the card centre by `300 * h/1080` px — the card must latch
        //    onto the floor slot. Tapping a card only *selects* it (the old
        //    behaviour: a tap loop), so a downward swipe is the only selection.
        //    A page that survives five drags is wedged: release the frame to the
        //    recovery ladder (never refresh the stall clock with endless swipes).
        if (theme_pack_drag_tries >= 5) {
            step = backToLobby(frame, "MIRROR_THEME_PACK_RECOVER");
            return true;
        }
        int start_x = std::clamp(packs[best_idx].tap_x, 20, fw - 20);
        int start_y = std::clamp(packs[best_idx].tap_y, 20, fh - 20);
        const int extra_drag = std::min(theme_pack_drag_tries, 2) * 60;
        const int dy = static_cast<int>(
            std::lround(static_cast<float>(300 + extra_drag) * s));
        const int end_y = std::clamp(start_y + dy, start_y + 1, fh - 10);
        ++theme_pack_drag_tries;
        step = swipeStep("MIRROR_THEME_PACK_DRAG", start_x, start_y, start_x,
                         end_y, 1400,
                         "drag theme pack \"" + best_name + "\" (w=" +
                             std::to_string(best_weight) + ") downward",
                         450);
        step.anchor = id::kMirrorThemePackFeatures;
        return true;
    }

    /// Upstream `enter_mir_with_star()`: the dreaming-star screen that follows the
    /// team selection. Three steps, one decision per frame:
    ///
    ///   A. sync the "convert stars to cost" toggle once,
    ///   B. pick the 10 star cards (`0` off, `1` base, `2` `+`, `3` `++`),
    ///   C. enter the mirror and confirm.
    ///
    /// Card geometry is upstream's anchor arithmetic off `coins_assets`:
    /// `first = (coins.x - 1800*s, coins.y + 300*s)`, `400*s` per column,
    /// `480*s` per row; the `+`/`++` upgrades sit at `x -+ 80*s, y + 320*s`.
    bool handleMirrorStarlight(const FrameView& frame, TaskStep& step) {
        if (task != "mirror_dungeon") return false;
        Hit coins = findWide(frame, id::kMirrorStarCoins);
        if (!coins.found) return false;

        const MirrorTeamConfig& team = activeMirrorTeam();
        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;

        // -- A: the star conversion toggle (once) --------------------------
        if (!starlight_convert_synced) {
            starlight_convert_synced = true;
            const char* wanted = team.use_starlight ? id::kMirrorStarNoConvert
                                                    : id::kMirrorStarConvert;
            Hit convert = find(frame, wanted);
            if (convert.found) {
                step = tapStep("MIRROR_STARLIGHT_CONVERT", wanted,
                               convert.match.tap_x, convert.match.tap_y, 900,
                               team.use_starlight
                                   ? "keep the stars as starlight"
                                   : "convert the stars into starting cost");
                return true;
            }
        }

        // -- B: pick the 10 star cards -------------------------------------
        // A uniform choice is upstream's "select all" shortcut: one click picks
        // every card, then the level plate raises them all.
        const int uniform_bonus = std::clamp(team.starlight_bonuses[0], 0, 3);
        bool uniform = true;
        for (int i = 1; i < 10; ++i) {
            if (std::clamp(team.starlight_bonuses[static_cast<std::size_t>(i)], 0, 3) !=
                uniform_bonus) {
                uniform = false;
                break;
            }
        }

        const int first_x =
            static_cast<int>(std::lround(coins.match.tap_x - 1800.0f * s));
        const int first_y =
            static_cast<int>(std::lround(coins.match.tap_y + 300.0f * s));
        auto cardX = [&](int index) {
            return std::clamp(static_cast<int>(std::lround(
                                  static_cast<float>(first_x) +
                                  400.0f * s * static_cast<float>(index % 5))),
                              10, fw - 10);
        };
        auto cardY = [&](int index) {
            return std::clamp(static_cast<int>(std::lround(
                                  static_cast<float>(first_y) +
                                  480.0f * s * static_cast<float>(index / 5))),
                              10, fh - 10);
        };

        if (!uniform && starlight_cursor < 10) {
            // A pending `+`/`++` upgrade is the second tap of a card and always
            // runs on the next tick, so both taps land on a settled UI.
            if (starlight_plus_pending) {
                starlight_plus_pending = false;
                const int index = starlight_cursor;
                const int bonus = std::clamp(
                    team.starlight_bonuses[static_cast<std::size_t>(index)], 0, 3);
                const int cx = cardX(index);
                const int cy = cardY(index);
                const int dx = bonus == 3 ? 80 : -80;
                const int px = std::clamp(
                    static_cast<int>(std::lround(static_cast<float>(cx) +
                                                 static_cast<float>(dx) * s)),
                    10, fw - 10);
                const int py = std::clamp(
                    static_cast<int>(std::lround(static_cast<float>(cy) +
                                                 320.0f * s)),
                    10, fh - 10);
                ++starlight_cursor;
                step = tapStep("MIRROR_STARLIGHT_PLUS", id::kMirrorStarCoins, px, py,
                               700,
                               bonus == 3 ? "upgrade star card to ++ (was +)"
                                          : "upgrade star card to +");
                return true;
            }

            // Cards set to `0` need no tap at all: skip them in one tick.
            while (starlight_cursor < 10 &&
                   team.starlight_bonuses[static_cast<std::size_t>(starlight_cursor)] ==
                       0) {
                ++starlight_cursor;
            }
            if (starlight_cursor < 10) {
                const int index = starlight_cursor;
                const int bonus = std::clamp(
                    team.starlight_bonuses[static_cast<std::size_t>(index)], 0, 3);
                const int cx = cardX(index);
                const int cy = cardY(index);
                if (bonus >= 2) starlight_plus_pending = true;
                else ++starlight_cursor;
                step = tapStep("MIRROR_STARLIGHT", id::kMirrorStarCoins, cx, cy, 400,
                               "select star card #" + std::to_string(index + 1) +
                                   " (level " + std::to_string(bonus) + ")");
                return true;
            }
        }

        if (uniform && uniform_bonus >= 1) {
            if (!starlight_all_tapped) {
                starlight_all_tapped = true;
                Hit all = find(frame, id::kMirrorStarAll);
                if (all.found) {
                    step = tapStep("MIRROR_STARLIGHT_ALL", id::kMirrorStarAll,
                                   all.match.tap_x, all.match.tap_y, 700,
                                   "select all 10 star cards");
                    return true;
                }
            }
            if (!starlight_level_tapped) {
                starlight_level_tapped = true;
                const char* level = uniform_bonus == 2 ? id::kMirrorStarLevelOne
                                     : uniform_bonus == 3 ? id::kMirrorStarLevelTwo
                                                          : nullptr;
                if (level != nullptr) {
                    Hit plate = find(frame, level);
                    if (plate.found) {
                        step = tapStep("MIRROR_STARLIGHT_LEVEL", level,
                                       plate.match.tap_x, plate.match.tap_y, 700,
                                       uniform_bonus == 3 ? "raise every star to ++"
                                                          : "raise every star to +");
                        return true;
                    }
                }
            }
        } else {
            // Individually chosen cards: the `select all` shortcut is skipped.
            starlight_all_tapped = true;
            starlight_level_tapped = true;
        }

        // -- C: enter the mirror and confirm -------------------------------
        Hit enter = find(frame, id::kMirrorStarEnter);
        if (enter.found && !starlight_enter_tapped) {
            starlight_enter_tapped = true;
            step = tapStep("MIRROR_STAR_ENTER", id::kMirrorStarEnter,
                           enter.match.tap_x, enter.match.tap_y, 900,
                           "enter the mirror with the selected stars");
            return true;
        }
        Hit confirm = find(frame, id::kMirrorStarConfirm);
        if (confirm.found) {
            step = tapStep("MIRROR_STAR_CONFIRM", id::kMirrorStarConfirm,
                           confirm.match.tap_x, confirm.match.tap_y, 900,
                           "confirm the star selection");
            return true;
        }
        return false;
    }

    /// Upstream `select_init_ego_gift()` (`mirror.py:888-975`), one decision per
    /// frame:
    ///   0) `ego_gift_get_confirm_assets` -> confirm the acquired gift; the
    ///      observe page without a target list -> `reject_gift_bbox` (skip).
    ///   1) No explicit observe gift list (`observe_ego_gift == false`, the app's
    ///      `observe_ego_gift_selected` is never populated by this core) => tap
    ///      `activate_gift_search_on_assets` once so Confirm goes straight to the
    ///      theme-pack page (upstream mirror.py:934).
    ///   2) Slash / pierce / blunt sit below the fold: drag `slash_gift_1`
    ///      upward by `400*s` until `blunt_gift_1_assets` is visible.
    ///   3) Tap the gift system's tab (`mirror/road_to_mir/<sys>_gift_assets`),
    ///      where `<sys>` is `opening_items_system` or, when unset, `archetype`.
    ///   4) Pick each row of `giftOrder()` one per frame: template @0.80 ->
    ///      template @0.70 -> upstream `_click_init_gift_row` anchor offset
    ///      (`x = cx - 340*s`, `dy = {-490, -330, -170}*s`, `s = h/1080`).
    ///   5) Tap `select_init_ego_gifts_confirm_assets`; if it is still on screen
    ///      after three confirms the gift picks did not register, so the cursor
    ///      restarts and the rows are picked again.
    bool handleMirrorInitGift(const FrameView& frame, TaskStep& step) {
        if (task != "mirror_dungeon") return false;

        // The acquired-gift popup outranks everything else on either page —
        // except while a shop visit is latched: `ego_gift_get_confirm_assets`
        // is also the shop's purchase/result plate and belongs to its FSM.
        if (!shop_controller.visitActive()) {
            Hit got_confirm =
                probe(frame, id::kMirrorGiftGetConfirm, SearchWindow::Clam);
            if (got_confirm.found) {
                step = tapStep("MIRROR_GIFT_GOT", id::kMirrorGiftGetConfirm,
                               got_confirm.match.tap_x, got_confirm.match.tap_y,
                               900, "confirm acquired starting E.G.O gift");
                return true;
            }
        }

        Hit search_on = find(frame, id::kMirrorGiftSearchOn);
        Hit search_off = find(frame, id::kMirrorGiftSearchOff);
        Hit confirm = find(frame, id::kMirrorGiftConfirm);

        // The Observe E.G.O Gift page (entered without a selected observe list,
        // i.e. from the observation widget on the banner) has to be rejected.
        const bool on_init_page = search_on.found || search_off.found || confirm.found;
        Hit observe_reject =
            probe(frame, id::kMirrorObserveReject, SearchWindow::Clam);
        if (observe_reject.found && !on_init_page) {
            step = tapStep("MIRROR_OBSERVE_REJECT", id::kMirrorObserveReject,
                           observe_reject.match.tap_x, observe_reject.match.tap_y,
                           900, "skip observe E.G.O gift page");
            return true;
        }
        if (!on_init_page) return false;

        const MirrorTeamConfig& team = activeMirrorTeam();
        const int gift_sys = team.openingItemsSystem();
        const std::string sys_name(MirrorTeamConfig::archetypeName(gift_sys));
        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s1080 = static_cast<float>(fh) / 1080.0f;

        // 1) Upstream mirror.py:934: the core never has an explicit observe gift
        //    list, so the observation switch is forced OFF before Confirm.
        //    An *unknown* switch state (neither anchor visible) must not block
        //    the row picks: upstream's `click_element` simply no-ops there.
        if (!init_gift_observe_synced) {
            if (search_on.found) {
                init_gift_observe_synced = true;
                step = tapStep("MIRROR_GIFT_OBSERVE",
                               id::kMirrorGiftSearchOn, search_on.match.tap_x,
                               search_on.match.tap_y, 700,
                               "disable E.G.O gift observation (no target list)");
                return true;
            }
            init_gift_observe_synced = true;
        }

        // 2) Slash / pierce / blunt: drag the grid up until blunt_gift_1 shows.
        if (gift_sys >= 7 && !init_gift_scrolled) {
            if (find(frame, id::kMirrorGiftBluntAnchor).found) {
                init_gift_scrolled = true;
            } else {
                Hit slash = find(frame, id::kMirrorGiftSlashScroll);
                if (slash.found) {
                    const int dy = static_cast<int>(std::lround(400.0f * s1080));
                    const int y2 = std::clamp(slash.match.tap_y - dy, 20, fh - 20);
                    step = swipeStep("MIRROR_GIFT_SCROLL", slash.match.tap_x,
                                     slash.match.tap_y, slash.match.tap_x, y2, 700,
                                     "scroll starting E.G.O gift archetypes");
                    step.anchor = id::kMirrorGiftSlashScroll;
                    return true;
                }
                init_gift_scrolled = true;
            }
        }

        // 3) Tap the configured gift system's tab once (upstream
        //    `select_system`). The tab may still be animating on the first
        //    frames, so a miss waits and retries a bounded number of times —
        //    giving up after `kGiftTabMissBudget` frames keeps a manifest
        //    without the tab sprite from stalling the page.
        if (!init_gift_archetype_tapped) {
            const std::string gift_id =
                "mirror/road_to_mir/" + sys_name + "_gift_assets";
            Hit tab = find(frame, gift_id.c_str());
            if (tab.found) {
                init_gift_archetype_tapped = true;
                step = tapStep("MIRROR_GIFT_TAB", gift_id, tab.match.tap_x,
                               tab.match.tap_y, 750,
                               "open the " + sys_name + " E.G.O gift tab");
                return true;
            }
            if (++init_gift_tab_misses < 3) {
                step = waitStep("MIRROR_GIFT_TAB", 400,
                                "waiting for the " + sys_name + " gift tab");
                return true;
            }
            // Give up on the tab tap: the row picks / anchor offsets still work.
            init_gift_archetype_tapped = true;
        }

        // 4) Pick the starting E.G.O gifts one row per frame. The order comes
        //    from the app's JSON array (`"opening_items_order": [2, 1, 3]`) or,
        //    for legacy configs, the upstream `start_gift` preset.
        const std::vector<int>& order = team.giftOrder();
        if (init_gift_order_cursor < static_cast<int>(order.size())) {
            const int gift_id =
                std::clamp(order[static_cast<std::size_t>(init_gift_order_cursor)],
                           1, 3);
            const std::string sprite_id =
                "mirror/road_to_mir/select_init_gift/" + sys_name +
                "_ego_gift_" + std::to_string(gift_id);
            Hit hit = find(frame, sprite_id.c_str());
            if (!hit.found) hit = find(frame, sprite_id.c_str(), 0.70f);
            ++init_gift_order_cursor;
            if (hit.found) {
                step = tapStep("MIRROR_INIT_GIFT_PICK", sprite_id,
                               hit.match.tap_x, hit.match.tap_y, 500,
                               "pick starting E.G.O gift #" +
                                   std::to_string(gift_id) + " (" + sys_name + ")");
                return true;
            }
            // Anchor-offset fallback (`_click_init_gift_row`).
            static constexpr float kRowDy[3] = {-490.0f, -330.0f, -170.0f};
            const int cx = confirm.found
                               ? confirm.match.tap_x
                               : static_cast<int>(std::lround(1054.0f * fw / 1280.0f));
            const int cy = confirm.found
                               ? confirm.match.tap_y
                               : static_cast<int>(std::lround(587.0f * fh / 720.0f));
            const int gx = std::clamp(
                static_cast<int>(std::lround(static_cast<float>(cx) - 340.0f * s1080)),
                20, fw - 20);
            const int gy = std::clamp(
                static_cast<int>(std::lround(
                    static_cast<float>(cy) + kRowDy[gift_id - 1] * s1080)),
                20, fh - 20);
            step = tapStep("MIRROR_INIT_GIFT_ROW", id::kMirrorGiftConfirm, gx, gy,
                           500,
                           "pick starting E.G.O gift row #" +
                               std::to_string(gift_id) + " (anchor offset)");
            return true;
        }

        // 5) Confirm. Three confirms without the page closing means a gift click
        //    was swallowed: reset the cursor and redo the three picks, at most
        //    once (upstream's `loop_count` budget covers the whole page).
        if (confirm.found) {
            ++init_gift_confirm_taps;
            if (init_gift_confirm_taps >= 3) {
                init_gift_confirm_taps = 0;
                if (init_gift_retries_used < 2) {
                    ++init_gift_retries_used;
                    init_gift_order_cursor = 0;
                    step = waitStep("MIRROR_GIFT_CONFIRM", 400,
                                    "gift selection did not register; retrying rows");
                    return true;
                }
                // Budget spent: let the confirm through anyway so the stall
                // watchdog (or the next page) decides, never an endless loop.
            }
            step = tapStep("MIRROR_GIFT_CONFIRM", id::kMirrorGiftConfirm,
                           confirm.match.tap_x, confirm.match.tap_y, 1200,
                           "confirm the starting E.G.O gift");
            return true;
        }
        return false;
    }

    // ---- encounter reward cards (`reward_card.py`) -----------------------

    /// Port of `tasks/mirror/reward_card.py::get_reward_card`.
    ///
    /// `select_encounter_reward_card_assets` is the page *title* - it stays on
    /// screen after the reward is taken - so it is a presence predicate, never a
    /// tap target. The real flow picks one `gain_*` card in upstream's priority
    /// order, then taps `get_reward_card_confirm_assets`; if the confirm stays on
    /// screen it is re-tapped only after `_CLAIM_RETRY_DELAY` (5 s).
    bool handleMirrorRewardCard(const FrameView& frame, TaskStep& step) {
        // An Encounter Reward Card screen NEVER appears inside a Mirror Shop
        // visit; short-circuit so Shop Skill Replacement / Enhance checkmarks
        // can never be mistaken for `get_reward_card_confirm_assets`.
        if (shop_controller.visitActive()) {
            reward_card_stage = 0;
            reward_card_empty_waits = 0;
            reward_card_retry_at_ms = 0;
            return false;
        }
        const char* const* const card_order =
            rewardCardModel(reward_cards_select);
        // Strictly Clam on all three predicates, and NEVER treat a bare 24x18
        // checkmark (`get_reward_card_confirm_assets`) as a reward-card page
        // unless we already selected a card (`reward_card_stage == 1`).
        const bool title_found =
            probe(frame, id::kMirrorEncounterReward, SearchWindow::Clam).found;
        const bool continue_found =
            probe(frame, id::kMirrorContinueChoosing, SearchWindow::Clam).found;
        const bool confirm_found =
            reward_card_stage == 1 &&
            probe(frame, id::kMirrorRewardCardConfirm, SearchWindow::Clam).found;
        const bool page = title_found || continue_found || confirm_found;
        if (!page) {
            // A card was picked: reset the stage for the next encounter.
            if (reward_card_stage != 0) {
                reward_card_stage = 0;
                reward_card_retry_at_ms = 0;
            }
            reward_card_empty_waits = 0;
            return false;
        }

        // `continue_choosing_assets` returns to card selection.
        Hit again = probe(frame, id::kMirrorContinueChoosing, SearchWindow::Clam);
        if (again.found) {
            reward_card_stage = 0;
            reward_card_empty_waits = 0;
            step = tapStep("MIRROR_REWARD_CARD", id::kMirrorContinueChoosing,
                           again.match.tap_x, again.match.tap_y, 900,
                           "choose another reward card");
            return true;
        }

        const int64_t now = nowMs();
        if (reward_card_stage == 1) {
            Hit confirm = probe(frame, id::kMirrorRewardCardConfirm,
                                SearchWindow::Clam, 0.75f);
            if (confirm.found) {
                if (now < reward_card_retry_at_ms) {
                    step = waitStep("MIRROR_REWARD_CARD", 500,
                                    "reward card confirm still visible; waiting");
                    step.anchor = id::kMirrorRewardCardConfirm;
                    step.matched = true;
                    return true;
                }
                reward_card_retry_at_ms = now + kClaimRetryDelayMs;
                step = tapStep("MIRROR_REWARD_CARD", id::kMirrorRewardCardConfirm,
                               confirm.match.tap_x, confirm.match.tap_y, 900,
                               "claim the selected reward card (retry)");
                return true;
            }
            // The confirm is gone (the reward was granted) but the page has not
            // changed yet: hold the stage for one beat.
            step = waitStep("MIRROR_REWARD_CARD", 500,
                            "waiting for the reward card page to close");
            return true;
        }

        // Stage 0: pick the best `gain_*` card on screen (the configured
        // priority table, upstream `reward_card_model[reward_cards_select]`).
        for (std::size_t i = 0; i < kRewardCardModelSize; ++i) {
            const char* card_id = card_order[i];
            Hit card = findWide(frame, card_id);
            if (!card.found) continue;
            reward_card_stage = 1;
            reward_card_empty_waits = 0;
            reward_card_retry_at_ms = 0;
            step = tapStep("MIRROR_REWARD_CARD", card_id, card.match.tap_x,
                           card.match.tap_y, 700,
                           std::string("select reward card ") + card_id);
            return true;
        }

        // Only the title is visible: wait briefly for the cards to render,
        // bounded at 3 ticks so a false title match can never swallow frames
        // indefinitely.
        if (++reward_card_empty_waits <= 3) {
            step = waitStep("MIRROR_REWARD_CARD", 500,
                            "waiting for the reward cards to render");
            step.anchor = id::kMirrorEncounterReward;
            step.matched = true;
            return true;
        }
        return false;
    }

    // ---- mid-run E.G.O gift acquisition (`mirror.py:1441-1594`) ----------

    /// An Event screen is up (one of its buttons/labels is visible). Strictly
    /// Clam: the acquire-gift rung must never mistake an event for a gift popup
    /// (live phone 12:25:58-12:26:12: "waiting for the E.G.O gift cards" hid
    /// the Event screen for 14+ frames).
    bool eventScreenVisible(const FrameView& frame) {
        static const char* const event_ids[] = {
            id::kEventSkip,          id::kEventChoices,
            id::kEventContinue,      id::kEventProceed,
            id::kEventCommence,      id::kEventCommenceBattle,
            id::kEventPerformCheck,  id::kEventFirstOption};
        for (const char* event_id : event_ids) {
            if (probe(frame, event_id, SearchWindow::Clam).found) return true;
        }
        return false;
    }

    /// Drops every mid-run gift-popup latch (the page closed, or it was never
    /// ours).
    void resetAcquireGiftPage() {
        acquire_gift_page_active = false;
        acquire_gift_wait_ticks = 0;
        acquire_gifts_picked = 0;
        acquire_gift_select_taps = 0;
    }

    /// Port of `mirror.py::acquire_ego_gift(type=1)` for the mid-run "pick a
    /// gift" popup:
    ///
    ///   * `acquire_ego_gift_card` is matched with `matchAll` (one to five cards);
    ///   * each card's crop `(x - 50*s, y - 300*s, x + 450*s, y + 350*s)` is
    ///     OCR'd to drop the white-gossypium EXP gift (unless
    ///     `not_skip_whitegossypium`) and demote "owned" gifts;
    ///   * `ego_gift_get_bbox` is OCR'd once to read how many picks are allowed
    ///     (`0/1`/`1/2` -> 1, `0/2`/`2/2` -> 2, fallback 1);
    ///   * that many cards are tapped once each, then
    ///     `acquire_ego_gift_select_assets` (settle 1200 ms).
    ///
    /// `acquire_gifts_picked` is the per-page tap counter, so a card that stays
    /// on screen is never re-tapped into an accidental deselect.
    bool handleMirrorAcquireGift(const FrameView& frame, TaskStep& step) {
        // `ego_gift_get_confirm_assets` is a 38x37 icon: Clam only (upstream's
        // default model), never Normal/Aggressive.
        const Hit gift_confirm =
            probe(frame, id::kMirrorGiftGetConfirm, SearchWindow::Clam);
        if (gift_confirm.found) {
            resetAcquireGiftPage();
            step = tapStep("MIRROR_ACQUIRE_GIFT", id::kMirrorGiftGetConfirm,
                           gift_confirm.match.tap_x, gift_confirm.match.tap_y, 900,
                           "confirm the acquired E.G.O gift");
            return true;
        }
        // Upstream `acquire_ego_gift(type=2)`: the box icon AND the Refuse
        // button together open the refusal flow. Both are Clam-only; the
        // refusal ladder below owns those taps (refuse -> confirm -> Select),
        // so release this frame.
        const Hit gift_box =
            probe(frame, id::kMirrorAcquireGiftBox, SearchWindow::Clam);
        const Hit refuse =
            probe(frame, id::kMirrorRefuseGift, SearchWindow::Clam);
        if (gift_box.found && refuse.found) {
            resetAcquireGiftPage();
            return false;
        }
        // Gift CARDS are the only real "pick a gift" signal (upstream matches
        // `acquire_ego_gift_card` with `find_type="image_with_multiple_targets"`
        // before doing anything). A box icon or the 64x18 Select strip alone is
        // status art that false-matched Event screens.
        const std::vector<AnchorMatch> cards =
            matchAll(frame, id::kMirrorAcquireGift, 60);
        if (!cards.empty() && !acquire_gift_page_active) {
            acquire_gift_page_active = true;
            acquire_gift_wait_ticks = 0;
        }
        if (!acquire_gift_page_active) {
            acquire_gifts_picked = 0;
            acquire_gift_select_taps = 0;
            return false;
        }
        // Clam only: the Select button sits at a fixed 64x18 spot.
        const Hit select =
            probe(frame, id::kMirrorAcquireGiftSelect, SearchWindow::Clam);
        // An Event screen is NOT a gift popup: release the frame immediately so
        // `handleMirrorEvent` (the next rung) can drive it.
        if (cards.empty() && !select.found && eventScreenVisible(frame)) {
            resetAcquireGiftPage();
            return false;
        }
        // The popup was latched but has no card and no Select yet (its close
        // animation). Wait at most `kAcquireGiftWaitBudget` frames, then let the
        // rest of the mirror pipeline run - never an unbounded wait.
        if (cards.empty() && !select.found) {
            if (++acquire_gift_wait_ticks > kAcquireGiftWaitBudget) {
                resetAcquireGiftPage();
                return false;
            }
            step = waitStep("MIRROR_ACQUIRE_GIFT", 400,
                            "waiting for the E.G.O gift cards");
            return true;
        }

        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;

        // How many picks this popup allows. OCR only; fallback = 1.
        int needed = 1;
        if (ocr != nullptr && ocr->available()) {
            const AnchorDef bbox = anchors.anchorById(id::kMirrorEgoGiftGetBbox);
            int bx = 0;
            int by = 0;
            int bw = fw;
            int bh = fh;
            if (bbox.valid() && bbox.roi.width > 0) {
                const double sx = static_cast<double>(fw) / 1280.0;
                const double sy = static_cast<double>(fh) / 720.0;
                bx = static_cast<int>(std::lround(bbox.roi.x * sx));
                by = static_cast<int>(std::lround(bbox.roi.y * sy));
                bw = static_cast<int>(std::lround(bbox.roi.width * sx));
                bh = static_cast<int>(std::lround(bbox.roi.height * sy));
            }
            const std::string json = ocr->runOcr(frame, bx, by, bw, bh);
            const jsonlite::Value root = jsonlite::parse(json, nullptr);
            const jsonlite::Value* lines = root.find("lines");
            if (lines != nullptr && lines->isArray() && lines->size() > 0) {
                std::string text;
                for (std::size_t i = 0; i < lines->size(); ++i) {
                    const jsonlite::Value* tv = lines->at(i).find("text");
                    if (tv != nullptr) text += std::string(tv->asString());
                }
                // Strip spaces: "1 / 2" -> "1/2".
                text.erase(std::remove_if(text.begin(), text.end(),
                                          [](unsigned char c) {
                                              return std::isspace(c) != 0;
                                          }),
                           text.end());
                if (text.find("0/2") != std::string::npos ||
                    text.find("2/2") != std::string::npos ||
                    text.find("/2") != std::string::npos) {
                    needed = 2;
                }
            }
        }

        // Build the candidate list (OCR filters are best-effort; with no OCR
        // engine every card is a valid pick).
        struct Candidate {
            AnchorMatch card;
            bool owned = false;
        };
        std::vector<Candidate> candidates;
        for (const AnchorMatch& card : cards) {
            bool skip = false;
            bool owned = false;
            if (ocr != nullptr && ocr->available()) {
                const int left = std::max(
                    0, static_cast<int>(std::lround(static_cast<double>(card.tap_x) -
                                                    50.0 * s)));
                const int top = std::max(
                    0, static_cast<int>(std::lround(static_cast<double>(card.tap_y) -
                                                    300.0 * s)));
                const int right = std::min(
                    fw, static_cast<int>(std::lround(static_cast<double>(card.tap_x) +
                                                     450.0 * s)));
                const int bottom = std::min(
                    fh, static_cast<int>(std::lround(static_cast<double>(card.tap_y) +
                                                     350.0 * s)));
                const int cw = std::max(1, right - left);
                const int ch = std::max(1, bottom - top);
                const std::string json = ocr->runOcr(frame, left, top, cw, ch);
                const jsonlite::Value root = jsonlite::parse(json, nullptr);
                const jsonlite::Value* lines = root.find("lines");
                if (lines != nullptr && lines->isArray()) {
                    std::string text;
                    for (std::size_t i = 0; i < lines->size(); ++i) {
                        const jsonlite::Value* tv = lines->at(i).find("text");
                        if (tv != nullptr) {
                            if (!text.empty()) text += ' ';
                            text += std::string(tv->asString());
                        }
                    }
                    std::string lowered = text;
                    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                                   [](unsigned char c) { return std::tolower(c); });
                    if (!config.not_skip_whitegossypium &&
                        (lowered.find("white") != std::string::npos ||
                         lowered.find("gossypium") != std::string::npos ||
                         text.find("白棉花") != std::string::npos)) {
                        skip = true;
                    }
                    if (lowered.find("owned") != std::string::npos ||
                        text.find("已持有") != std::string::npos) {
                        owned = true;
                    }
                }
            }
            if (skip) continue;
            candidates.push_back(Candidate{card, owned});
        }
        // Stable sort keeps upstream's order for gifts with equal ownership.
        std::stable_sort(candidates.begin(), candidates.end(),
                         [](const Candidate& a, const Candidate& b) {
                             return !a.owned && b.owned;
                         });

        if (!candidates.empty() && acquire_gifts_picked < needed) {
            const AnchorMatch& pick =
                candidates[static_cast<std::size_t>(acquire_gifts_picked)].card;
            ++acquire_gifts_picked;
            acquire_gift_wait_ticks = 0;
            step = tapStep("MIRROR_ACQUIRE_GIFT", id::kMirrorAcquireGift,
                           pick.tap_x, pick.tap_y, 700,
                           "pick E.G.O gift #" + std::to_string(acquire_gifts_picked) +
                               " of " + std::to_string(needed));
            return true;
        }

        // Confirm the picks (the button stays on screen until the popup closes,
        // and a swallowed tap must be allowed to retry). Bounded: three Select
        // taps with the cards gone mean the popup is not responding; release the
        // frame instead of tapping a stale sprite forever.
        if (select.found &&
            (acquire_gifts_picked >= needed || candidates.empty())) {
            if (acquire_gift_select_taps >= 3) {
                resetAcquireGiftPage();
                return false;
            }
            ++acquire_gift_select_taps;
            acquire_gift_wait_ticks = 0;
            step = tapStep("MIRROR_ACQUIRE_GIFT", id::kMirrorAcquireGiftSelect,
                           select.match.tap_x, select.match.tap_y, 1200,
                           "confirm the acquired E.G.O gifts");
            return true;
        }

        // Cards are visible but there is nothing left to pick and Select has
        // not rendered: bounded, then release (never an unbounded wait).
        if (++acquire_gift_wait_ticks > kAcquireGiftWaitBudget) {
            resetAcquireGiftPage();
            return false;
        }
        step = waitStep("MIRROR_ACQUIRE_GIFT", 400,
                        "waiting for the E.G.O gift cards");
        return true;
    }

    // ---- events (`event_handling.py` + `mirror.py:1339-1389`) -------------

    /// Port of `event_handling.py` + `mirror.py::event_handling` (1277-1407).
    ///
    /// Upstream order (`mirror.py:1339-1392`):
    ///
    ///   unknown -> select_to_gain_ego -> advantage_check
    ///   -> gain_a_ego_depending_on_result -> [choices + first_option]
    ///   -> perform_the_check_feature (pick the highest-success sinner)
    ///   -> continue -> proceed -> commence -> commence_battle -> skip.
    ///
    /// `event/select_first_option_assets` is a *choice card*, and upstream only
    /// ever taps it when `event/choices_assets` (the "Choices" header) is on
    /// screen at the same time (`mirror.py:1365-1368`). The old tail ladder
    /// tapped it unconditionally, so a false match on any framed dialog - the
    /// consequence screen after `gain_a_ego_depending_on_result` - was tapped at
    /// `[697, 196]` until the event wedged (live phone 13:59:57-14:00:50).
    ///
    /// Every choice tap now also carries a bounded escape, mirroring upstream's
    /// `event_chance` counter: two taps of the same card that leave the panel up
    /// step the cursor down to the next card; once every card has failed the
    /// handler stops picking and taps the terminal ladder / skip.
    bool handleMirrorEvent(const FrameView& frame, TaskStep& step) {
        // Upstream `mirror.py:329` checks the rare "choose an effect" event
        // BEFORE the event loop: click `event_effect_button` (0.75), then
        // `select_event_effect_confirm`.
        const Hit effect_button = find(frame, id::kEventEffectButton, 0.75f);
        if (effect_button.found) {
            resetEventChoiceCycle();
            event_effect_pending = true;  // accept its confirm on the next frame
            step = tapStep("MIRROR_EVENT", id::kEventEffectButton,
                           effect_button.match.tap_x, effect_button.match.tap_y,
                           900, "select the event effect");
            return true;
        }
        // The effect confirm is only valid for one frame after the effect
        // button was tapped; it is NEVER part of a generic tap ladder (those
        // run on the Shop too and hijacked it on the live phone).
        if (event_effect_pending) {
            event_effect_pending = false;
            const Hit effect_confirm =
                probe(frame, id::kEventEffectConfirm, SearchWindow::Clam);
            if (effect_confirm.found) {
                step = tapStep("MIRROR_EVENT", id::kEventEffectConfirm,
                               effect_confirm.match.tap_x,
                               effect_confirm.match.tap_y, 900,
                               "confirm the event effect");
                return true;
            }
        }

        // Every remaining rule below matches one of the five FULL-FRAME event
        // crops (`event/unknown_event`, `advantage_check`,
        // `gain_a_ego_depending_on_result`, ...). Without a real event screen
        // they false-match the Shop / reward art, so gate the whole body.
        if (!eventScreenVisible(frame)) return false;

        // ---- choice panel geometry (`mirror.py:1365`) ----------------------
        // Upstream `auto.model = "clam"` for the whole event loop, escalating to
        // `normal` after ~20 idle frames and `aggressive` after ~30
        // (`mirror.py:1397-1403`). The escalating window reproduces that: a
        // fresh frame is Clam-only (never a false match), and only a panel that
        // has genuinely drifted gets a wider search.
        const Hit choices = find(frame, id::kEventChoices);
        std::vector<AnchorMatch> cards;
        if (choices.found) {
            // Upstream's `image_with_multiple_targets` searches the whole
            // screenshot and NMS-dedupes at `min_dist=10` (`mirror.py:1305`);
            // 20 px keeps one 26x59 corner bracket from splitting into two.
            cards = matchAll(frame, id::kEventFirstOption, 20);
            if (cards.empty()) {
                const Hit first = find(frame, id::kEventFirstOption, 0.75f);
                if (first.found) cards.push_back(first.match);
            }
            std::sort(cards.begin(), cards.end(),
                      [](const AnchorMatch& a, const AnchorMatch& b) {
                          if (a.tap_y != b.tap_y) return a.tap_y < b.tap_y;
                          return a.tap_x < b.tap_x;
                      });
        }

        // Leaving the choice panel (or never having been on it) drops the
        // cursor, so the next event always starts on card #1 with a full
        // `event_chance` budget.
        if (!choices.found || cards.empty()) {
            resetEventChoiceCycle();
        }

        // ---- the check-feature screen owns the frame -----------------------
        // This MUST beat every choice tap: the consequence dialog after an
        // option can still show UI that false-matches `select_first_option`,
        // and tapping it there is the live-phone infinite loop.
        if (find(frame, id::kEventPerformCheck, 0.75f).found) {
            resetEventChoiceCycle();
            return handleEventSinnerChoice(frame, step);
        }

        // Exactly the requested priority:
        //   ego_gift_get_confirm -> unknown -> select_to_gain_ego ->
        //   advantage_check -> gain_a_ego_depending_on_result -> effect_confirm
        // `ego_gift_get_confirm_assets` is a 38x37 icon: Clam only (upstream's
        // default model), never Normal/Aggressive.
        // While a shop visit is latched, this shared plate is the shop's
        // purchase/result dialog — never the event rung's (live 12-14
        // 22:25:01-05).
        if (!shop_controller.visitActive()) {
            const Hit gift_confirm =
                probe(frame, id::kMirrorGiftGetConfirm, SearchWindow::Clam);
            if (gift_confirm.found &&
                tapsOf(id::kMirrorGiftGetConfirm) <
                    tapBudgetFor(id::kMirrorGiftGetConfirm)) {
                noteTapOf(id::kMirrorGiftGetConfirm);
                step = tapStep("MIRROR_EVENT", id::kMirrorGiftGetConfirm,
                               gift_confirm.match.tap_x,
                               gift_confirm.match.tap_y, 900,
                               "confirm the acquired E.G.O gift");
                return true;
            }
        }
        static const LadderEntry head_ladder[] = {
            {id::kEventUnknown, 900},
            {id::kEventAdvantageCheck, 900},
            {id::kEventGainEgoOnResult, 900},
        };
        if (tapLadder(frame, head_ladder,
                      sizeof(head_ladder) / sizeof(head_ladder[0]),
                      "MIRROR_EVENT", step)) {
            return true;
        }

        // `select_to_gain_ego`: multiple targets, tap the top-left-most first
        // (upstream sorts `(y, x)`).
        const std::vector<AnchorMatch> gain_ego =
            matchAll(frame, id::kEventSelectToGainEgo, 40);
        if (!gain_ego.empty()) {
            std::vector<AnchorMatch> sorted = gain_ego;
            std::sort(sorted.begin(), sorted.end(),
                      [](const AnchorMatch& a, const AnchorMatch& b) {
                          if (a.tap_y != b.tap_y) return a.tap_y < b.tap_y;
                          return a.tap_x < b.tap_x;
                      });
            step = tapStep("MIRROR_EVENT", id::kEventSelectToGainEgo,
                           sorted.front().tap_x, sorted.front().tap_y, 900,
                           "select the E.G.O gift option");
            return true;
        }

        // ---- terminal buttons before any choice picking --------------------
        // Upstream taps these after the option block (`mirror.py:1379-1386`),
        // but they are mutually exclusive with a live choice panel
        // (Continue/Proceed/Commence only render *after* an option was taken).
        // Ranking them first means a false-matched card can never steal a frame
        // from a real terminator. `tapLadder` uses the escalating window, which
        // is upstream's own `clam -> normal -> aggressive` rotation.
        static const LadderEntry terminal_ladder[] = {
            {id::kEventContinue, 900},
            {id::kEventProceed, 900},
            {id::kEventCommence, 900},
            {id::kEventCommenceBattle, 900},
        };
        if (tapLadder(frame, terminal_ladder,
                      sizeof(terminal_ladder) / sizeof(terminal_ladder[0]),
                      "MIRROR_EVENT", step)) {
            return true;
        }

        // ---- choice picking (only with the "Choices" header) --------------
        if (choices.found && !cards.empty() && !event_options_dead) {
            const int count = static_cast<int>(cards.size());
            int index = event_option_index;
            if (index < 0 || index >= count) index = 0;

            // The previous tap on this card did not advance the panel: walk
            // down to the next card (upstream's multi-target / `event_chance`
            // fallback taps the whole list; a strict step-down is gentler and
            // bounded identically).
            if (event_option_taps >= kEventChoiceTapBudget) {
                ++event_option_steps;
                event_option_taps = 0;
                if (event_option_steps >= count) {
                    // Every card has swallowed its taps: the panel is not
                    // interactive (locked option, wrong screen). Stop picking.
                    event_options_dead = true;
                } else {
                    index = (index + 1) % count;
                    event_option_index = index;
                }
            }

            if (!event_options_dead) {
                const AnchorMatch& pick = cards[static_cast<std::size_t>(index)];
                ++event_option_taps;
                if (--event_chance <= 0) event_options_dead = true;
                const int fw = frame.width > 0 ? frame.width : 1280;
                const float sx = static_cast<float>(fw) / 1280.0f;
                const int interior_x = std::min(
                    fw - 10,
                    pick.tap_x + static_cast<int>(std::lround(
                                     kEventOptionInteriorOffset * sx)));
                step = tapStep("MIRROR_EVENT", id::kEventFirstOption,
                               interior_x, pick.tap_y, 900,
                               "pick event option #" + std::to_string(index + 1) +
                                   " of " + std::to_string(count));
                return true;
            }
        }

        // Choices header without a card, or a dead/locked panel: the last
        // resort is upstream's `skip` (`mirror.py:1391`, `times=6`). The
        // anti-spin ladder bounds it; the stall watchdog is the final backstop.
        const Hit skip = find(frame, id::kEventSkip);
        if (skip.found &&
            (!event_options_dead ||
             event_dead_skip_taps < kEventDeadSkipBudget)) {
            if (event_options_dead) ++event_dead_skip_taps;
            step = tapStep("MIRROR_EVENT", id::kEventSkip, skip.match.tap_x,
                           skip.match.tap_y, 700,
                           event_options_dead
                               ? "skip the stalled event choice"
                               : "skip the event");
            return true;
        }

        // A required choice disables Skip (the button stays drawn but greyed
        // out: live 06:14 event swallowed 85 Skip taps over 3 minutes). After a
        // bounded number of Skip tries, press the option row interiors directly
        // - both the matched row and the next stacked row, since the bracket
        // sprite often only matches the first row - with a longer press.
        if (event_options_dead && skip.found && choices.found && !cards.empty() &&
            event_dead_center_taps < kEventDeadCenterBudget) {
            const int fw = frame.width > 0 ? frame.width : 1280;
            const int fh = frame.height > 0 ? frame.height : 720;
            const float sx = static_cast<float>(fw) / 1280.0f;
            const float sy = static_cast<float>(fh) / 720.0f;
            const int count = static_cast<int>(cards.size());
            const int row = event_dead_center_taps % 2;
            const int col = (event_dead_center_taps / 2) % count;
            const AnchorMatch& card = cards[static_cast<std::size_t>(col)];
            const int x = std::min(
                fw - 10,
                card.tap_x + static_cast<int>(std::lround(
                                 kEventOptionInteriorOffset * sx)));
            const int y = std::min(
                fh - 10,
                card.tap_y + static_cast<int>(std::lround(
                                 (row * kEventRowPitch) * sy)));
            ++event_dead_center_taps;
            const int gesture = kEventDeadPressMs;
            step = swipeStep("MIRROR_EVENT", x, y, x, y, 900,
                             "press event option interior row " +
                                 std::to_string(row + 1),
                             gesture);
            step.anchor = id::kEventFirstOption;
            return true;
        }

        // Dead choice panel with no terminal button yet: hold one frame so the
        // next render can reveal Continue/Proceed (never re-tap a stale card).
        // Bounded, so a genuinely unrecoverable event releases the frame to the
        // caller's recovery ladder instead of waiting forever.
        if (event_options_dead) {
            if (++event_dead_wait_ticks <= kEventDeadWaitBudget) {
                step = waitStep("MIRROR_EVENT", 500,
                                "event choice is locked; waiting for the terminal button");
                // Marker only: this is the panel, never a card tap target.
                step.anchor = id::kEventChoices;
                step.matched = true;
                return true;
            }
            return false;
        }

        // Nothing at all matched: let the caller's idle ladder decide.
        return false;
    }

    /// Upstream `decision_event_handling()`: pick the sinner with the highest
    /// success chance. Red badges are blacked out first so a "very low" red
    /// badge cannot be read as "very high" orange, then `very_high` -> `high` ->
    /// `normal` are tried at 0.74. A failed match falls through to `low` ->
    /// `very_low`, and finally rotates the bottom sinner row every 750 ms.
    bool handleEventSinnerChoice(const FrameView& frame, TaskStep& step) {
        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;
        const int64_t now = nowMs();
        if (now - event_action_ms < 750) {
            step = waitStep("MIRROR_EVENT_CHECK", 750,
                            "event check: waiting for the badge animation");
            step.anchor = id::kEventPerformCheck;
            step.matched = true;
            return true;
        }

        // Black out the red (low/very-low) badges inside `all_sinner_bbox`, then
        // match the success levels against the *cleaned* pixels. Without a real
        // RGBA frame (host scripted source) the blackout is skipped and the
        // anchor source answers directly.
        FrameView cleaned = frame;
        std::vector<uint8_t> blacked;
        const AnchorDef bbox = anchors.anchorById(id::kEventAllSinnerBbox);
        if (frame.valid() && bbox.valid() && bbox.roi.width > 0) {
            const double sx = static_cast<double>(fw) / 1280.0;
            const double sy = static_cast<double>(fh) / 720.0;
            blackOutRedRgba(blacked, frame,
                            static_cast<int>(std::lround(bbox.roi.x * sx)),
                            static_cast<int>(std::lround(bbox.roi.y * sy)),
                            static_cast<int>(std::lround(bbox.roi.width * sx)),
                            static_cast<int>(std::lround(bbox.roi.height * sy)));
            if (!blacked.empty()) {
                cleaned.rgba_data = blacked.data();
                cleaned.stride = fw * 4;
            }
        }

        static const char* const kSuccessLevels[] = {
            id::kEventVeryHigh, id::kEventHigh, id::kEventNormal};
        for (const char* level : kSuccessLevels) {
            Hit hit = probe(cleaned, level, SearchWindow::Normal, 0.74f);
            if (!hit.found) continue;
            event_action_ms = now;
            event_sinner_offset = 0;
            step = tapStep("MIRROR_EVENT_CHECK", level, hit.match.tap_x,
                           hit.match.tap_y, 900,
                           std::string("event check: pick the ") + level + " sinner");
            return true;
        }

        // No success badge survived the blackout: try the warn levels on the
        // raw frame (upstream re-screenshots without the red blackout).
        static const char* const kWarnLevels[] = {id::kEventLow, id::kEventVeryLow};
        for (const char* level : kWarnLevels) {
            Hit hit = findWide(frame, level, 0.74f);
            if (!hit.found) continue;
            event_action_ms = now;
            event_sinner_offset = 0;
            step = tapStep("MIRROR_EVENT_CHECK", level, hit.match.tap_x,
                           hit.match.tap_y, 900,
                           std::string("event check: pick the ") + level + " sinner");
            return true;
        }

        // Rotating fallback: `(150 + 140 * idx) * s, 1300 * s`, one per 750 ms.
        const int index = event_sinner_offset % 12;
        event_sinner_offset = (event_sinner_offset + 1) % 12;
        event_action_ms = now;
        const int x = static_cast<int>(
            std::lround(static_cast<double>(150 + 140 * index) * s));
        const int y = static_cast<int>(std::lround(1300.0 * s));
        step = tapStep("MIRROR_EVENT_CHECK", id::kEventAllSinnerBbox,
                       std::clamp(x, 10, fw - 10), std::clamp(y, 10, fh - 10), 750,
                       "event check: rotating the sinner fallback");
        return true;
    }

    /// Upstream `search_road.py::get_node_weight` on one candidate node.
    /// `matches` is filled by the caller's visual pass; the class weights are
    /// the upstream priority (`shop 3, event 3, battle 2, risky 1, focused 0`,
    /// abnormality-focused 0). The Boss wins every slot: upstream's route graph
    /// treats `boss_battle` as the floor's terminal node (`all_node_weight` 6),
    /// and `get_node_weight` never returns a Boss weight because its five
    /// template probes have no Boss sprite - ours must, or a Boss that happens
    /// to sit in a road slot is ranked below an ordinary battle and the floor
    /// never ends. The ONNX head calls it `boss_battle`; accept `boss` too.
    static int nodeWeight(const std::string& class_name) {
        if (class_name == "boss_battle" || class_name == "boss") return 6;
        if (class_name == "shop" || class_name == "event") return 3;
        if (class_name == "battle") return 2;
        if (class_name == "risky_encounter") return 1;
        if (class_name == "focused_encounter" ||
            class_name == "abnormality_focused_encounter") {
            return 0;
        }
        return -5;
    }

    /// Map page rung (`search_road.py`):
    ///   * keyboard modes never tap a road stripe: simple = 2x DPAD_UP then
    ///     `enter_assets`; full navigation = DPAD_UP/DOWN towards the best node;
    ///   * visual pathing locates the bus over the WHOLE frame, drags the camera
    ///     into a comfortable alignment box (`bus.x 120*s..1040*s`,
    ///     `bus.y 440*s..920*s`) with upstream's 1.5 s gesture aimed at
    ///     `(400*s, 690*s)` and at most five attempts, gathers
    ///     `best.onnx` nodes (or the five node crops when ORT is absent), and taps
    ///     the next column as `bus + road[k]` for the three upstream slots
    ///     (`mid (500,50)`, `down (500,450)`, `up (500,-400)`), ranked by the
    ///     detections near each slot. A road that never reveals `enter_assets` is
    ///     marked tried and the next legal road is attempted; nodes left of the
    ///     bus column are never tap targets, and with no bus the page only pans /
    ///     waits (it never taps an unanchored detection).
    bool handleMirrorMapPage(const FrameView& frame, TaskStep& step) {
        // `road_in_mir/legend_assets` is the map-page detector; strictly Clam
        // (the map art false-matches it under Normal/Aggressive).
        Hit legend = probe(frame, id::kMirrorLegend, SearchWindow::Clam);
        if (!legend.found) {
            if (map_page_active) {
                // Leaving the map page: drop the node detector session so
                // `best.onnx` (and its ORT arena) never stays pinned (RSS <= 250MB).
                map_page_active = false;
                map_nodes.clear();
                map_nodes_scanned = false;
                map_tapped_pending_enter = false;
                map_camera_drags = 0;
                map_enter_retries = 0;
                resetMapRoadState();
                // Back on the map: any event choice cycle in flight is over.
                resetEventChoiceCycle();
                if (ocr != nullptr && config.release_node_detector) {
                    ocr->releaseNodeDetector();
                }
            }
            return false;
        }
        if (!map_page_active) {
            // Entering the map page means a new mirror run started: the hub /
            // Resume entry surface is behind us and any reward visit is over.
            mirror_entry_active = false;
            resetMirrorRewardVisit(/*clear_latch=*/true);
            tap_counts.clear();
            if (completed != mirror_setup_completed) {
                // A previous run finished: the next run uses the next team
                // preset, so the whole setup (team/starlight/gift) restarts.
                mirror_setup_completed = completed;
                resetMirrorRunState();
            }
            map_nodes_scanned = false;
            map_tapped_pending_enter = false;
            map_camera_drags = 0;
            map_enter_retries = 0;
            resetMapRoadState();
            // A fresh map page means the previous event (if any) is over.
            resetEventChoiceCycle();
            // Do NOT reset `mirror_floor` / `floor_detect_failed` /
            // `floor_detect_step` here: a map page is re-entered after every
            // node/battle, and re-opening the floor settings each time was the
            // live-phone stall. The floor is measured only while it is still
            // unknown (`stepMirrorFloorDetect()` early-returns otherwise), or
            // advanced in place by `handleMirrorThemePack()`.
        }
        map_page_active = true;

        // `mirror.py:328-333` + `get_floor.py`: read the floor on the map page
        // when it is still unknown (mid-run entry, or a pack page that could not
        // be measured). Bounded by `floor_detect_failed`.
        if (stepMirrorFloorDetect(frame, step, id::kMirrorExitSetting))
            return true;

        const int fh = frame.height > 0 ? frame.height : 720;
        const float s = static_cast<float>(fh) / 1440.0f;

        // ---- keyboard modes ----------------------------------------------
        if (config.mirror_keyboard_navigation ||
            config.mirror_keyboard_simple_pathfinding) {
            // Simple pathfinding: 2x DPAD_UP settles, then `enter_assets`.
            if (config.mirror_keyboard_simple_pathfinding) {
                Hit enter = findWide(frame, id::kMirrorEnter);
                // Two DPAD_UP presses first (upstream `search_road_simple_
                // keyboard`), each followed by a 1 s settle; only after the
                // second may `enter_assets` be tapped.
                if (map_key_stage < 2) {
                    ++map_key_stage;
                    step = keyStep(
                        "MIRROR_MAP_KEYBOARD", keys::kDpadUp, 1000,
                        map_key_stage == 1
                            ? "inject KEYCODE_DPAD_UP (simple keyboard path)"
                            : "inject KEYCODE_DPAD_UP, second node (simple "
                              "keyboard path)");
                    step.matched = true;
                    return true;
                }
                if (enter.found) {
                    map_key_stage = 0;
                    step = tapStep("MIRROR_MAP_ENTER", id::kMirrorEnter,
                                   enter.match.tap_x, enter.match.tap_y,
                                   kMirrorNodeSettleMs,
                                   "enter the selected mirror node");
                    return true;
                }
                step = waitStep("MIRROR_MAP_KEYBOARD", 1000,
                                "waiting for the node enter button");
                return true;
            }

            // Full keyboard navigation: move the cursor towards the best node.
            if (map_key_stage == 0) {
                if (map_nodes_scanned && !map_nodes.empty()) {
                    map_key_stage = 1;
                    const int key =
                        map_dpad_direction < 0 ? keys::kDpadUp : keys::kDpadDown;
                    step = keyStep("MIRROR_MAP_KEYBOARD", key, 1000,
                                   map_dpad_direction < 0
                                       ? "inject KEYCODE_DPAD_UP (node direction)"
                                       : "inject KEYCODE_DPAD_DOWN (node direction)");
                    step.matched = true;
                    return true;
                }
                scanMapNodes(frame, nullptr);
                step = waitStep("MIRROR_MAP_SCAN", 250,
                                "scanned the mirror map nodes");
                return true;
            }
            Hit enter = findWide(frame, id::kMirrorEnter);
            if (!enter.found) {
                step = waitStep("MIRROR_MAP_KEYBOARD", 1000,
                                "waiting for the node enter button");
                return true;
            }
            map_key_stage = 0;
            step = tapStep("MIRROR_MAP_ENTER", id::kMirrorEnter,
                           enter.match.tap_x, enter.match.tap_y,
                           kMirrorNodeSettleMs, "enter the selected mirror node");
            return true;
        }

        // ---- visual / touch pathing --------------------------------------
        // A road was tapped last frame: `enter_assets` must appear. Upstream
        // `search_road.py` sleeps 1.25 s and probes the button; a road with no
        // connecting path never shows it, so this road is marked tried and the
        // next legal road is attempted instead of re-tapping the same pixel.
        Hit enter = findWide(frame, id::kMirrorEnter);
        if (map_tapped_pending_enter) {
            if (enter.found) {
                map_tapped_pending_enter = false;
                map_pending_road = -1;
                map_pending_boss = false;
                map_pending_bus_click = false;
                map_boss_tried = false;
                map_enter_retries = 0;
                // A connected tap is real progress: a later bus position may
                // try every road again.
                map_tried_roads_mask = 0;
                step = tapStep("MIRROR_MAP_ENTER", id::kMirrorEnter,
                               enter.match.tap_x, enter.match.tap_y,
                               kMirrorNodeSettleMs, "enter the selected node");
                return true;
            }
            if (++map_enter_retries < kMirrorNodeEnterWaits) {
                step = waitStep("MIRROR_MAP_NODE", 700,
                                "waiting for the node enter button");
                return true;
            }
            map_tapped_pending_enter = false;
            map_enter_retries = 0;
            // Upstream `enter_next_node()` fallback: tapping the bus anchor
            // itself can open the node-confirm panel even when the offset road
            // tap missed. Only mark the shortcut spent; never mark a road.
            if (map_pending_bus_click) {
                map_pending_bus_click = false;
                map_bus_click_tried = true;
                step = waitStep(
                    "MIRROR_MAP_NODE", 250,
                    "bus click did not open the node panel; trying the bus-anchored roads");
                return true;
            }
            // The Boss is not one of the three fixed road slots: it gets its
            // own bounded attempt and then falls back to the road slots.
            if (map_pending_boss) {
                map_pending_boss = false;
                map_boss_tried = true;
                step = waitStep(
                    "MIRROR_MAP_NODE", 250,
                    "boss node did not open; trying the bus-anchored roads");
                return true;
            }
            // This road does not connect (`enter_assets` never appeared): mark
            // it tried so the picker moves on to the next legal road.
            if (map_pending_road >= 0) {
                map_tried_roads_mask |= (1 << map_pending_road);
            }
            map_pending_road = -1;
            // Upstream `enter_next_node()` fallback: after a road tap fails to
            // reveal `enter_assets`, tap the bus anchor itself and probe Enter
            // again. On the live game the offset slot can miss the node's
            // hitbox while tapping the bus opens the node-confirm panel; try
            // this once per road cycle so we never spin blindly on the bus.
            if (!map_bus_click_tried && map_have_bus_pos) {
                map_tapped_pending_enter = true;
                map_pending_bus_click = true;
                map_pending_road = -1;
                map_pending_boss = false;
                map_enter_retries = 0;
                step = tapStep("MIRROR_MAP_NODE", "mirror_node",
                               map_last_bus_x, map_last_bus_y,
                               kMirrorNodeSettleMs,
                               "tap the bus anchor after the road tap missed");
                return true;
            }
            step = waitStep("MIRROR_MAP_NODE", 250,
                            "road did not connect; trying the next mirror road");
            return true;
        }
        // Enter is already on screen (a previous tap registered late).
        if (enter.found) {
            step = tapStep("MIRROR_MAP_ENTER", id::kMirrorEnter,
                           enter.match.tap_x, enter.match.tap_y,
                           kMirrorNodeSettleMs, "enter the mirror node");
            return true;
        }

        // ---- bus anchor (`search_road.py`) -------------------------------
        // The bus can sit ANYWHERE on the map before it is aligned, so it is
        // probed over the whole frame rather than a narrow window.
        Hit bus = probe(frame, id::kMirrorMyBus, SearchWindow::Aggressive);
        if (!bus.found) {
            // Bus lost: NEVER fall back to unanchored YOLO detections. Those
            // tapped arbitrary left-of-bus pixels (`[160, 223]`, `[366, 184]`)
            // on the live phone. The 6-step pan ladder pulls an overshot bus
            // back on screen; past that the map page waits (without refreshing
            // the stall clock) and the stall watchdog relaunches the game.
            map_nodes.clear();
            map_nodes_scanned = false;
            ++map_bus_misses;
            if (map_bus_misses <= kMirrorBusMissPanLimit) {
                // The pan table is authored in 720p coordinates; scale by
                // `fh / 720` (NOT the 1440p `s`, which halved the swipe and
                // turned the recenter into a tiny `[120,180] -> [380,180]`
                // top-left drag on the live phone, undoing itself each frame).
                const float s720 = static_cast<float>(fh) / 720.0f;
                const MirrorRecenterPan& pan =
                    kMirrorBusMissPans[(map_bus_misses - 1) % kMirrorBusMissPanCount];
                const int pan_x1 = static_cast<int>(std::lround(
                    static_cast<double>(pan.x1) * static_cast<double>(s720)));
                const int pan_y1 = static_cast<int>(std::lround(
                    static_cast<double>(pan.y1) * static_cast<double>(s720)));
                const int pan_x2 = static_cast<int>(std::lround(
                    static_cast<double>(pan.x2) * static_cast<double>(s720)));
                const int pan_y2 = static_cast<int>(std::lround(
                    static_cast<double>(pan.y2) * static_cast<double>(s720)));
                step = swipeStep("MIRROR_MAP_RECENTER", pan_x1, pan_y1, pan_x2,
                                 pan_y2, 800,
                                 "bus lost: panning the mirror map to find it",
                                 kMirrorPanMs);
                step.anchor = id::kMirrorMyBus;
                step.matched = false;
                return true;
            }
            if (map_bus_misses < kMirrorBusMissLimit) {
                step = waitStep("MIRROR_MAP_RECENTER", 500,
                                "bus lost: waiting for the map to settle");
                return true;
            }
            // Bounded recovery exhausted: wait, but do not report progress so
            // the stall ladder can recover a genuinely wedged map page.
            step = waitStep("MIRROR_MAP_RECENTER", 1500,
                            "bus lost: waiting for the stall watchdog");
            return true;
        }
        map_bus_misses = 0;

        // A significant bus move (a node was entered, or the camera panned)
        // means every road may connect from the new cell again, and the map is
        // demonstrably scrollable (drop the boundary latch).
        if (map_have_bus_pos &&
            (std::abs(static_cast<long long>(bus.match.tap_x) - map_last_bus_x) >
                 40 ||
             std::abs(static_cast<long long>(bus.match.tap_y) - map_last_bus_y) >
                 40)) {
            map_tried_roads_mask = 0;
            map_nodes_scanned = false;
            map_boss_tried = false;
            map_bus_click_tried = false;
            map_camera_edge = false;
            map_drag_stalls = 0;
            map_drag_prev_valid = false;
        }
        map_last_bus_x = bus.match.tap_x;
        map_last_bus_y = bus.match.tap_y;
        map_have_bus_pos = true;

        // Camera auto-recenter: upstream `search_road.py` drags the bus down
        // into `y in (675*s, 700*s)` (at 720p: ~337..350) so all three road
        // slots (`bus.y - 200 / +25 / +225`) stay inside the interactive map
        // area. Our old loose box `y in [220,460]` accepted the live bus at
        // y=264, which put the `up` slot at y=64 under the top HUD and let the
        // three fixed slots cycle without ever opening a node. Horizontally
        // we keep the gentler Android box (`x in [60,520]`): dragging to the
        // exact `x=40` target overshot the bus off the left edge at 1.3x
        // ScrollRect gain (live phone 21:16:53), while any x in this box keeps
        // the next column (`bus.x + 250`) on screen.
        //
        // `drag_time = 1.5` and at most `change_times = 5` attempts. At the
        // map's RIGHT scroll edge (the Boss column) the horizontal target is
        // unreachable, so measure the drags: two in a row that do not move the
        // bus mean the boundary is reached, and dragging further only wastes
        // 1.5 s per attempt (and can shift the Boss pixel a pending tap aimed
        // at).
        const bool aligned = bus.match.tap_x >= static_cast<int>(120.0f * s) &&
                             bus.match.tap_x <= static_cast<int>(1040.0f * s) &&
                             bus.match.tap_y >= static_cast<int>(660.0f * s) &&
                             bus.match.tap_y <= static_cast<int>(800.0f * s);
        if (!aligned && !map_camera_edge && map_drag_prev_valid) {
            const int moved_x =
                std::abs(bus.match.tap_x - map_drag_prev_bus_x);
            const int moved_y =
                std::abs(bus.match.tap_y - map_drag_prev_bus_y);
            if (moved_x <= kMirrorBusStallPx && moved_y <= kMirrorBusStallPx) {
                ++map_drag_stalls;
            } else {
                map_drag_stalls = 0;
            }
            if (map_drag_stalls >= kMirrorCameraEdgeStallLimit) {
                map_camera_edge = true;
            }
        }
        if (!aligned && !map_camera_edge &&
            map_camera_drags < kMirrorCameraDragLimit) {
            ++map_camera_drags;
            map_drag_prev_bus_x = bus.match.tap_x;
            map_drag_prev_bus_y = bus.match.tap_y;
            map_drag_prev_valid = true;
            // Recenter vertically to upstream's `690*s` row (=345 at 720p).
            // Keep the current x when it is already in the safe horizontal
            // box so the drag is purely vertical; otherwise pull it toward
            // `(400*s, 690*s) = (200, 345)` with the 200 px left cushion.
            const bool x_aligned =
                bus.match.tap_x >= static_cast<int>(120.0f * s) &&
                bus.match.tap_x <= static_cast<int>(1040.0f * s);
            const int target_x = x_aligned
                ? bus.match.tap_x
                : static_cast<int>(std::lround(400.0 * s));
            const int target_y = static_cast<int>(std::lround(690.0 * s));
            step = swipeStep("MIRROR_MAP_CAMERA", bus.match.tap_x,
                             bus.match.tap_y, target_x, target_y, 500,
                             "drag the mirror map camera (bus anchor)",
                             kMirrorCameraDragMs);
            step.anchor = id::kMirrorMyBus;
            return true;
        }

        if (!map_nodes_scanned) {
            scanMapNodes(frame, &bus);
            // A queue: one scan per frame, the tap happens on the next one.
            step = waitStep("MIRROR_MAP_SCAN", 250, "scanned the mirror map nodes");
            return true;
        }

        // A detected Boss in the adjacent column is clicked at its own centre.
        // This is the Boss-column case the fixed slots miss: at the right scroll
        // edge the Boss can sit farther right than `bus + 500*s` and/or one row
        // off `+50 / +450 / -400*s`, so every slot tap misses and the bot fell
        // through to the road-failure loop, then the stall watchdog exited the
        // run. Upstream identifies the `boss_battle` node and routes to it.
        if (!map_boss_tried) {
            const int fw = frame.width > 0 ? frame.width : 1280;
            const DetectedNode* boss =
                adjacentBossNode(bus.match.tap_x, s, fw, fh);
            if (boss != nullptr) {
                map_tapped_pending_enter = true;
                map_pending_boss = true;
                map_pending_road = -1;
                map_enter_retries = 0;
                step = tapStep("MIRROR_MAP_NODE", "mirror_node", boss->cx,
                               boss->cy, kMirrorNodeSettleMs,
                               "tap the floor boss node");
                return true;
            }
        }

        // Choose the best UNTRIED road of the three bus-anchored slots.
        const int road = pickMirrorRoad(bus.match.tap_x, bus.match.tap_y, s,
                                        map_tried_roads_mask);
        if (road >= 0) {
            const int road_x = static_cast<int>(std::lround(
                static_cast<double>(bus.match.tap_x) +
                static_cast<double>(kMirrorRoadDx) * s));
            const int road_y = static_cast<int>(std::lround(
                static_cast<double>(bus.match.tap_y) +
                static_cast<double>(kMirrorRoadDy[road]) * s));
            const int fw = frame.width > 0 ? frame.width : 1280;
            if (road_x > 0 && road_x < fw && road_y > 0 && road_y < fh) {
                map_tapped_pending_enter = true;
                map_pending_road = road;
                map_pending_boss = false;
                map_enter_retries = 0;
                step = tapStep(
                    "MIRROR_MAP_NODE", "mirror_node", road_x, road_y,
                    kMirrorNodeSettleMs,
                    std::string("tap mirror road ") +
                        (road == 0 ? "mid" : road == 1 ? "down" : "up"));
                return true;
            }
            // Out of frame: this slot can never be a legal tap here.
            map_tried_roads_mask |= (1 << road);
        }

        // Every road tried without a connection. Restart the cycle after a
        // settle tick (upstream `search_road_default_distance` loops the slots);
        // the wait does not refresh the stall clock, so a truly wedged map page
        // still reaches the watchdog.
        map_tried_roads_mask = 0;
        // A full road cycle failed: re-arm the bus-click shortcut (upstream
        // `enter_next_node()` retries the bus after each failed road) and give
        // a detected Boss another attempt too.
        map_bus_click_tried = false;
        map_boss_tried = false;
        step = waitStep("MIRROR_MAP_NODE", 600,
                        "no mirror road connected; re-scanning the map");
        return true;
    }

    /// Gathers the map's candidate nodes once per frame:
    ///   1. `ocr->detectNodes()` (best.onnx) - unavailable in the host build;
    ///   2. otherwise the node crops (`event`, `shop`, `battle`,
    ///      `focused_encounter`, `risky_encounter`, `boss_battle`) via
    ///      `matchAll`.
    ///
    /// Only nodes the bus can actually reach are kept: left of
    /// `bus.tap_x + 130 * h/720` or inside the bus's own cell are dropped (the
    /// live-phone `[160, 223]` / `[366, 184]` phantom taps). Without a bus the
    /// list stays EMPTY - no unanchored node may ever be tapped. The best
    /// vertical direction feeds the keyboard-navigation DPAD choice.
    void scanMapNodes(const FrameView& frame, const Hit* bus_hit) {
        map_nodes.clear();
        map_nodes_scanned = true;

        const Hit bus = bus_hit != nullptr ? *bus_hit
                                           : probe(frame, id::kMirrorMyBus,
                                                   SearchWindow::Aggressive);
        if (!bus.found) {
            map_dpad_direction = 0;
            return;
        }

        const int fh = frame.height > 0 ? frame.height : 720;
        const float s720 = static_cast<float>(fh) / 720.0f;
        const int reach_min_x =
            bus.match.tap_x + static_cast<int>(std::lround(130.0 * s720));

        std::vector<DetectedNode> candidates;
        if (ocr != nullptr) {
            candidates = ocr->detectNodes(frame, 0.40f, 0.40f);
        }
        if (candidates.empty()) {
            static const char* const kNodeCrops[] = {
                id::kMirrorNodeEvent, id::kMirrorNodeShop, id::kMirrorNodeBattle,
                id::kMirrorNodeFocused, id::kMirrorNodeRisky,
                id::kMirrorNodeBoss};
            static const char* const kNodeClasses[] = {
                "event", "shop", "battle", "focused_encounter",
                "risky_encounter", "boss_battle"};
            for (std::size_t i = 0; i < sizeof(kNodeCrops) / sizeof(kNodeCrops[0]);
                 ++i) {
                const std::vector<AnchorMatch> hits = matchAll(frame, kNodeCrops[i]);
                for (const AnchorMatch& hit : hits) {
                    DetectedNode node;
                    node.class_name = kNodeClasses[i];
                    node.score = hit.score;
                    node.x = hit.match_x;
                    node.y = hit.match_y;
                    node.cx = hit.tap_x;
                    node.cy = hit.tap_y;
                    candidates.push_back(node);
                }
            }
        }

        int up_votes = 0;
        int down_votes = 0;
        for (const DetectedNode& node : candidates) {
            // Unreachable: left of the bus column, or inside the bus cell.
            if (node.cx < reach_min_x) continue;
            if (std::abs(node.cx - bus.match.tap_x) < 60 &&
                std::abs(node.cy - bus.match.tap_y) < 60) {
                continue;
            }
            if (node.cy < bus.match.tap_y) {
                ++up_votes;
            } else {
                ++down_votes;
            }
            map_nodes.push_back(node);
        }
        map_dpad_direction = down_votes > up_votes ? 1 : -1;
    }

    /// The floor Boss if the model placed it in the column NEXT to the bus.
    /// `scanMapNodes()` has already dropped everything left of / inside the bus
    /// cell, so only the column distance has to be checked: `500*s` is the
    /// upstream column gap, and 0.6x..1.4x of it accepts the right-scroll-edge
    /// squeeze without ever clicking a Boss two columns away.
    [[nodiscard]] const DetectedNode* adjacentBossNode(int bus_x, float s, int fw,
                                                       int fh) const {
        const double min_dx =
            static_cast<double>(kMirrorRoadDx) * kMirrorBossColumnMinScale * s;
        const double max_dx =
            static_cast<double>(kMirrorRoadDx) * kMirrorBossColumnMaxScale * s;
        const DetectedNode* best = nullptr;
        for (const DetectedNode& node : map_nodes) {
            if (node.class_name != "boss_battle" && node.class_name != "boss") {
                continue;
            }
            const double dx = static_cast<double>(node.cx - bus_x);
            if (dx < min_dx || dx > max_dx) continue;
            if (node.cx < 0 || node.cx >= fw || node.cy < 0 || node.cy >= fh) {
                continue;
            }
            if (best == nullptr || node.score > best->score) best = &node;
        }
        return best;
    }

    /// `search_road.py::_get_next_position` + `get_node_weight`: ranks the three
    /// bus-relative road slots (`mid (500,50)`, `down (500,450)`,
    /// `up (500,-400)` at the 1440p baseline) by the weight of the YOLO node
    /// inside each `+-140*s` box. Untried roads always come first; then the
    /// higher weight, then upstream's slot order (mid, down, up).
    ///
    /// A road with no matching detection still gets tried (`-5`, cheaper than
    /// nothing) because upstream `search_road_default_distance` clicks every
    /// legal slot in turn when the model misses a node.
    [[nodiscard]] int pickMirrorRoad(int bus_x, int bus_y, float s,
                                     int tried_mask) const {
        static constexpr int kNoNode = -5;
        // All three roads already failed to connect: let the caller settle and
        // restart the cycle instead of re-tapping a known-dead road.
        if ((tried_mask & 0b111) == 0b111) return -1;
        int best_road = -1;
        int best_weight = 0;
        bool best_tried = true;
        for (int road = 0; road < 3; ++road) {
            const bool tried = (tried_mask & (1 << road)) != 0;
            const int slot_x = static_cast<int>(std::lround(
                static_cast<double>(bus_x) +
                static_cast<double>(kMirrorRoadDx) * s));
            const int slot_y = static_cast<int>(std::lround(
                static_cast<double>(bus_y) +
                static_cast<double>(kMirrorRoadDy[road]) * s));
            int weight = kNoNode;
            for (const DetectedNode& node : map_nodes) {
                const float radius = kMirrorRoadMatchRadius * s;
                if (std::abs(static_cast<float>(node.cx - slot_x)) > radius ||
                    std::abs(static_cast<float>(node.cy - slot_y)) > radius) {
                    continue;
                }
                weight = std::max(weight, nodeWeight(node.class_name));
            }
            if (best_road < 0 || (best_tried && !tried) ||
                (best_tried == tried && weight > best_weight)) {
                best_road = road;
                best_weight = weight;
                best_tried = tried;
            }
        }
        return best_road;
    }

    /// Any anchor that means "the Mirror Hub / Resume dialog owns this frame":
    /// the big Enter button, the mirror card's enter arrow, the Resume text of
    /// the continue popup, or the team/quick-start plates. While one is on
    /// screen the bot must never click the Drive/Window nav underneath it (that
    /// closed the popup), tap a blank corner or inject Esc.
    bool mirrorEntrySurfaceVisible(const FrameView& frame) {
        static const char* const kSurface[] = {
            id::kMirrorResume,        id::kMirrorEnterMirror,
            id::kMirrorEnterAssets,   id::kMirrorQuickStart,
            id::kMirrorEnterMirrorConfirm,
        };
        for (const char* anchor_id : kSurface) {
            if (probe(frame, anchor_id, SearchWindow::Normal).found) return true;
        }
        return false;
    }

    /// Re-arms the entry anchors once per Mirror Hub visit, so taps spent on a
    /// previous run can never exhaust the budget of the current re-entry.
    void resetEntryTapCounts() {
        resetTapCount(id::kMirrorResume);
        resetTapCount(id::kMirrorEnterMirror);
        resetTapCount(id::kMirrorEnterAssets);
        resetTapCount(id::kMirrorQuickStart);
    }

    bool handleMirrorEntry(const FrameView& frame, TaskStep& step) {
        const bool entry_surface = mirrorEntrySurfaceVisible(frame);
        if (entry_surface) {
            if (!mirror_entry_active) {
                mirror_entry_active = true;
                resetEntryTapCounts();
            }
        } else {
            mirror_entry_active = false;
        }

        // `enter_mirror_confirm` is NOT here: it is only valid on the Mirror
        // Team page (handled by `handleMirrorTeam()`), never on the Shop.
        static const LadderEntry entry_ladder[] = {
            {id::kMirrorResume, 1200},
            {id::kMirrorEnterMirror, 1200},
            {id::kMirrorEnterAssets, 1200},
            {id::kMirrorQuickStart, 1200},
        };
        if (tapLadder(frame, entry_ladder,
                      sizeof(entry_ladder) / sizeof(entry_ladder[0]),
                      "MIRROR_ENTRY", step)) {
            return true;
        }

        // The hub / Resume dialog is on screen but its tappable anchor has not
        // rendered yet (a transition frame) or a tap was swallowed. WAIT: the
        // Drive / mirror-card buttons are still visible underneath the modal,
        // and tapping them is exactly what closed the resume popup on the live
        // phone. Upstream `road_to_mir` only ever clicks the popup's own
        // buttons and re-screenshots otherwise.
        if (entry_surface) {
            TaskStep wait =
                waitStep("MIRROR_ENTRY", 500,
                         "mirror hub: waiting for the resume/enter button");
            wait.matched = true;  // a known screen, not a lost one
            step = wait;
            return true;
        }

        Hit mirror = find(frame, id::kMirrorDungeons);
        if (mirror.found) {
            step = tapStep("MIRROR_ENTRY", id::kMirrorDungeons, mirror.match.tap_x,
                           mirror.match.tap_y, 1200, "open the mirror dungeon");
            return true;
        }
        Hit drive = find(frame, id::kDrive);
        if (drive.found) {
            step = tapStep("MIRROR_ENTRY", id::kDrive, drive.match.tap_x,
                           drive.match.tap_y, 900, "open the drive panel");
            return true;
        }
        return false;
    }

    TaskStep runMirror(const FrameView& frame) {
        // ---- 0: battle bookkeeping (consumed before any screen rung) ------
        // The previous frame was recognised (a tap / a matched wait): the
        // unknown-screen streak is broken, no matter how long it had grown.
        if (idle_ticks == 0) mirror_unknown_ticks = 0;
        // Consume the previous battle's result first: the next battle then
        // starts on a clean latch instead of inheriting run N's P/Enter stage.
        if (combat_finished) {
            combat_finished = false;
            battle_visible_latched = false;
            combat_touch_stage = 0;
        }
        // A battle STARTS when the screen transitions not visible -> visible:
        // the P/Enter sequencing and the touch fallback stage restart.
        const bool battle_visible = battleScreenVisible(frame);
        if (battle_visible) mirror_combat_ms = nowMs();
        if (battle_visible && !battle_visible_latched) {
            key_stage = 0;
            combat_touch_stage = 0;
            combat_finished = false;
            // Leaving the event into combat ends any choice cycle in flight.
            resetEventChoiceCycle();
        }
        battle_visible_latched = battle_visible;

        // ---- 1: rewards --------------------------------------------------
        if (handleMirrorRewards(frame, last_combat_step)) return last_combat_step;

        // ---- floor-3 / forfeit exit policy -------------------------------
        // `mirror.py:260-268`: the forfeit path is only taken *inside a run on
        // floor 4 or deeper*. Floor 1..3 never sees `clear_floor` tapped (that
        // would end the run early), and the exit ladder itself is gated on
        // `mirror_floor >= 4` so an unknown floor (0) can never forfeit.
        if (config.floor_3_exit && mirror_floor >= 4) {
            static const LadderEntry exit_ladder[] = {
                {id::kMirrorToWindowConfirm, 1200},
                {id::kMirrorToWindow, 1200},
            };
            if (tapLadder(frame, exit_ladder,
                          sizeof(exit_ladder) / sizeof(exit_ladder[0]),
                          "MIRROR_EXIT", last_combat_step)) {
                return last_combat_step;
            }
        }

        // ---- 2: theme pack ------------------------------------------------
        if (handleMirrorThemePack(frame, last_combat_step)) return last_combat_step;

        // ---- 3: E.G.O gift / reward modals (drawn OVER the map) -----------
        // Upstream `mirror.py` checks the reward-card and E.G.O gift modals
        // BEFORE map navigation. These popups are drawn over the Mirror Map
        // and the map legend stays visible behind the dim, so if they were
        // checked after the map rung the map handler would steal every frame,
        // lose the bus under the modal, and pan forever (live phone
        // 21:17:24-21:18:13: an acquired E.G.O gift popup over the map).
        // Never let the mid-run acquire-gift rung steal a shop dialog:
        // `ego_gift_get_confirm_assets` is shared by the shop's "gift acquired"
        // plate and the acquire popup. Live 12-14 22:25:01-05: `MIRROR_SHOP_BUY`
        // tapped a shelf gift (`buy_pending = true`), then this rung tapped the
        // confirm first, so the shop stage waited three ticks for a purchase
        // dialog that had already been dismissed. While a shop visit is latched
        // the shop FSM owns its own dialogs.
        if (!shop_controller.visitActive() &&
            handleMirrorAcquireGift(frame, last_combat_step)) {
            return last_combat_step;
        }
        if (handleMirrorRewardCard(frame, last_combat_step)) return last_combat_step;
        // Gift refusal / confirm popups. Strictly Clam: these are small plates
        // (`refuse_gift_assets` is 94x14 px) that false-matched Event screens
        // under Normal/Aggressive (the 12:26 live-phone hijack).
        static const struct {
            const char* id_id;
            int settle_ms;
            const char* message;
        } gift_rungs[] = {
            {id::kMirrorGiftGetConfirm, 900, "confirm the acquired E.G.O gift"},
            {id::kMirrorRefuseGiftConfirm, 900, "confirm refusing the E.G.O gift"},
            {id::kMirrorRefuseGift, 900, "refuse the E.G.O gift"},
            {id::kMirrorAcquireGiftSelect, 1200,
             "confirm the refused E.G.O gift"},
        };
        // These plates include `ego_gift_get_confirm_assets`, which the shop's
        // Buy/Fuse stages also use for their own purchase/result dialogs. While
        // a shop visit is latched the shop FSM owns them (same live 12-14
        // 22:25:01-05 hijack as the acquire-gift rung above).
        if (!shop_controller.visitActive()) {
            for (const auto& rung : gift_rungs) {
                const Hit hit = probe(frame, rung.id_id, SearchWindow::Clam);
                if (!hit.found) continue;
                if (tapsOf(rung.id_id) >= tapBudgetFor(rung.id_id)) continue;
                noteTapOf(rung.id_id);
                return tapStep("MIRROR_GIFT", rung.id_id, hit.match.tap_x,
                               hit.match.tap_y, rung.settle_ms, rung.message);
            }
        }

        // ---- 4: map page --------------------------------------------------
        if (handleMirrorMapPage(frame, last_combat_step)) return last_combat_step;

        // ---- 4b: combat ---------------------------------------------------
        // Upstream `mirror.py` reaches `_fight()` only after the pack page
        // (298) and the map (334) rungs, so the combat probes MUST run after
        // them. `battle/win_rate_card` is a full-frame `crop` that false-matches
        // the theme-pack art; probing it first injected a stray KEYCODE_P on
        // the Theme Pack screen on the live phone.
        if (handleCombat(frame, last_combat_step)) return last_combat_step;

        // ---- 4: node enter ------------------------------------------------
        Hit enter = findWide(frame, id::kMirrorEnter);
        if (enter.found) {
            return tapStep("MIRROR_ENTER_NODE", id::kMirrorEnter, enter.match.tap_x,
                           enter.match.tap_y, 1200, "enter the mirror node");
        }

        // ---- 5: team / starlight / initial E.G.O gift ----------------------
        // The preset drive the whole setup: team #, sinner formation, the 10
        // starlight cards and the starting E.G.O gift archetype.
        if (handleMirrorStarlight(frame, last_combat_step)) return last_combat_step;
        if (handleMirrorTeam(frame, last_combat_step)) return last_combat_step;
        if (handleMirrorInitGift(frame, last_combat_step)) return last_combat_step;

        // Residual setup plate. `level_confirm_assets` / `enter_mirror_confirm`
        // are gated inside `handleMirrorTeam()` (Mirror Team page only); tapping
        // them from a generic ladder hijacked the Shop on the live phone.
        static const LadderEntry setup_ladder[] = {
            {id::kMirrorTeamConfirm, 1200},
        };
        if (tapLadder(frame, setup_ladder,
                      sizeof(setup_ladder) / sizeof(setup_ladder[0]),
                      "MIRROR_SETUP", last_combat_step)) {
            return last_combat_step;
        }

        // ---- 6: battle entry ----------------------------------------------
        if (handleToBattle(frame, last_combat_step)) {
            return last_combat_step;
        }

        // ---- 8: events (`event_handling.py` + `mirror.py:1339-1389`) -------
        if (handleMirrorEvent(frame, last_combat_step)) return last_combat_step;

        // ---- 9: shop (modular `MirrorShopController` + `assets/rules.json`) -
        {
            const ShopAction shop_act = shop_controller.step(
                frame, activeMirrorTeam(), mirror_floor, anchors, anchor_source,
                ocr);
            if (shop_act.handled) {
                if (shop_act.action == "tap") {
                    return tapStep(shop_act.state, shop_act.anchor, shop_act.x,
                                   shop_act.y, shop_act.wait_ms,
                                   shop_act.message);
                }
                if (shop_act.action == "swipe") {
                    TaskStep sw = swipeStep(shop_act.state, shop_act.x,
                                            shop_act.y, shop_act.x2,
                                            shop_act.y2, shop_act.wait_ms,
                                            shop_act.message,
                                            shop_act.swipe_duration_ms);
                    sw.anchor = shop_act.anchor;
                    return sw;
                }
                TaskStep w =
                    waitStep(shop_act.state, shop_act.wait_ms, shop_act.message);
                w.anchor = shop_act.anchor;
                w.matched = true;
                return w;
            }
        }

        // ---- 10: entry ----------------------------------------------------
        if (handleMirrorEntry(frame, last_combat_step)) return last_combat_step;

        // ---- 11: mid-scene recovery ---------------------------------------
        // Nothing of the ten mirror rungs matched: we were started somewhere
        // else (mail, sinners, luxcavation, story, title screen). Recovery is a
        // LAST resort, not a reaction to two transition frames: `idle_ticks`
        // also counted tap cooldowns, so a mid-combat cut-in walked the live run
        // into `backToLobby()` after ~1.5 s (12-14 23:34:30-33). A sustained
        // unknown streak (>= kMirrorRecoverUnknownTicks frames, i.e. ~10 s at
        // the 500 ms cadence) is required, and never while a battle was seen
        // this recently - the run is still fighting even with the pause icon
        // hidden (cut-ins, damage / victory animations).
        const int64_t now = nowMs();
        const bool combat_recent =
            mirror_combat_ms > 0 && now - mirror_combat_ms < kMirrorCombatQuietMs;
        if (!combat_recent) {
            if (++mirror_unknown_ticks >= kMirrorRecoverUnknownTicks) {
                mirror_unknown_ticks = 0;
                return backToLobby(frame, "MIRROR_RECOVER_LOBBY");
            }
        } else if (mirror_unknown_ticks > 0) {
            // A battle frame in the streak restarts the unknown count.
            mirror_unknown_ticks = 0;
        }
        return waitStep("MIRROR_WAIT", 500, "mirror dungeon: waiting for a known screen");
    }

    // ---- observation / auto ---------------------------------------------

    TaskStep runObserve(const FrameView& frame) {
        TaskStep step = beginStep("idle", "OBSERVE");
        struct ProbeSpec {
            const char* id_id;
        };
        static const ProbeSpec specs[] = {
            {id::kWindow},        {id::kDrive},        {id::kMail},
            {id::kLuxcavation},   {id::kSeason},       {id::kMirrorDungeons},
            {"home/enkephalin_box_assets"},              {id::kTeamIdentify},
            {"enkephalin/all_in_assets"},                {"battle/win_rate_assets"},
            {id::kCombatPause},   {"base/connecting_assets"},
        };
        std::string detail;
        int matched = 0;
        for (const ProbeSpec& spec : specs) {
            Hit hit = probe(frame, spec.id_id, SearchWindow::Normal);
            if (!hit.found) continue;
            ++matched;
            step.anchor = spec.id_id;
            step.x = hit.match.tap_x;
            step.y = hit.match.tap_y;
            if (!detail.empty()) detail += ",";
            detail += std::string(spec.id_id) + "=" + jsonlite::number(hit.score(), 3);
        }
        step.matched = matched > 0;
        step.message = "observe: " + std::to_string(matched) + " anchors matched";
        if (!detail.empty()) step.message += " (" + detail + ")";
        state = step.state;
        last_message = step.message;
        if (sink != nullptr) sink->onLog(LogLevel::Info, "observe", step.message);
        return step;
    }

    TaskStep runAuto(const FrameView& frame) { return runObserve(frame); }

    // ---- batch ---------------------------------------------------------

    /// Loads `<resourceDir>/assets/theme_pack_list.json` (once per task run),
    /// combining BOTH Chinese (`*_cn`) and English lists for the active
    /// difficulty (`normal` vs `hard`), preserving negative weights & `未知`/`unknown`.
    ///
    /// `hard == true` ingests the `normal` lists FIRST and then the `hard`
    /// lists on top, so a hard entry overrides a shared normal name while
    /// normal-only entries stay available (upstream `config.py:673-680`).
    void loadThemePacks(bool hard) {
        theme_packs_loaded = true;
        theme_pack_prefs.clear();
        // The app's slider wins; the JSON's `preferred_thresholds` is only the
        // fallback for a config that did not send one.
        preferred_thresholds = config.preferred_thresholds == kPreferredThresholdsUnset
                                   ? 0
                                   : config.preferred_thresholds;
        bool app_threshold_set =
            config.preferred_thresholds != kPreferredThresholdsUnset;
        unknown_theme_pack_weight = -5;

        std::string dir = anchors.resourceDir();
        if (dir.empty()) dir = AnchorEngine::defaultResourceDir();
        if (!dir.empty() && dir.back() == '/') dir.pop_back();
        const std::string path = dir + "/assets/theme_pack_list.json";
        std::string error;
        const std::string json = jsonlite::readFile(path, &error);

        if (!json.empty()) {
            const jsonlite::Value root = jsonlite::parse(json, nullptr);
            if (root.isObject()) {
                if (const jsonlite::Value* thresholds = root.find("preferred_thresholds");
                    thresholds != nullptr && thresholds->isNumber() &&
                    !app_threshold_set) {
                    preferred_thresholds =
                        static_cast<int>(thresholds->asNumber(0.0));
                }
                std::vector<std::pair<int, std::string>> ordered;
                // `override_weights`: a later (hard) table replaces the weight
                // of an already-ingested name instead of duplicating it.
                auto ingest = [&](const char* map_key, bool override_weights) {
                    const jsonlite::Value* list = root.find(map_key);
                    if (list == nullptr || !list->isObject()) return;
                    for (std::size_t i = 0; i < list->size(); ++i) {
                        const std::string key(list->keyAt(i));
                        const int weight =
                            static_cast<int>(list->at(i).asNumber(0.0));
                        if (key.empty()) continue;
                        if (key == "未知" || key == "unknown") {
                            unknown_theme_pack_weight = weight;
                            continue;
                        }
                        if (override_weights) {
                            bool replaced = false;
                            for (auto& entry : ordered) {
                                if (entry.second == key) {
                                    entry.first = weight;
                                    replaced = true;
                                    break;
                                }
                            }
                            if (replaced) continue;
                        }
                        ordered.emplace_back(weight, key);
                    }
                };
                // Normal entries first; the hard tables then win on overlap.
                ingest("theme_pack_list_cn", false);
                ingest("theme_pack_list", false);
                if (hard) {
                    ingest("theme_pack_list_hard_cn", true);
                    ingest("theme_pack_list_hard", true);
                }
                std::stable_sort(ordered.begin(), ordered.end(),
                                 [](const auto& a, const auto& b) {
                                     return a.first > b.first;
                                 });
                for (auto& entry : ordered) {
                    theme_pack_prefs.emplace_back(std::move(entry.second),
                                                  entry.first);
                }
            }
        } else if (sink != nullptr) {
            sink->onLog(LogLevel::Warn, "theme-pack",
                        "theme_pack_list.json unavailable (" + path +
                            "); using drag fallback");
        }

        // The app's own weights win: they are explicit user preferences.
        for (std::size_t i = 0; i < config.theme_pack_weights.size(); ++i) {
            const std::string& app_id = config.theme_pack_weights[i];
            theme_pack_prefs.insert(
                theme_pack_prefs.begin() + static_cast<std::ptrdiff_t>(i),
                {app_id, 1000 - static_cast<int>(i)});
            const std::size_t underscore = app_id.find_last_of('_');
            if (underscore != std::string::npos && underscore + 1 < app_id.size()) {
                const std::string token = app_id.substr(underscore + 1);
                if (token.size() >= 4) {
                    theme_pack_prefs.push_back({token, 900 - static_cast<int>(i)});
                }
            }
        }
    }

    void beginTask(const std::string& task_id) {
        task = task_id;
        stage = 0;
        completed = 0;
        key_stage = 0;
        map_key_stage = 0;
        scroll_tries = 0;
        theme_pack_tries = 0;
        lobby_tries = 0;
        idle_ticks = 0;
        lobby_fallback_flips = 0;
        title_tap_index = 0;
        map_page_active = false;
        mirror_entry_active = false;
        combat_finished = false;
        team_selected = false;
        team_select_step = 0;
        team_scroll_pages_done = 0;
        reward_clear_latched = false;
        reward_claimed_latched = false;
        mirror_reward_stage = 0;
        mirror_reward_confirm_taps = 0;
        mirror_reward_acquired_taps = 0;
        mirror_reward_finish_taps = 0;
        mirror_reward_claim_taps = 0;
        mirror_reward_claim_at_ms = 0;
        mirror_unknown_ticks = 0;
        mirror_combat_ms = 0;
        mail_claim_tapped = false;
        mail_idle_ticks = 0;
        window_tab_confirmed = false;
        pass_tab_step = 0;
        pass_tab_probes = 0;
        pass_tab_open_misses = 0;
        pass_coin_taps_this_tab = 0;
        pass_sweep_ticks = 0;
        pass_coins_tapped.clear();
        pass_page_lost = false;
        pass_page_reopens = 0;
        pass_missions_opened = false;
        pass_missions_taps = 0;
        pass_missions_probe_ticks = 0;
        season_tap_count = 0;
        season_wait_ticks = 0;
        pass_open_wait_ticks = 0;
        battle_pass_opened = false;
        pass_claim_all_tapped = false;
        pass_confirm_tapped = false;
        pass_claim_checks = 0;
        battle_pass_probes = 0;
        pick_attempts = 0;
        pick_skip = 0;
        pass_seasonal_page2_done = false;
        continuous_batch_size = 1;
        continuous_combat_armed = false;
        lunacy_refreshes_done = 0;
        lunacy_refresh_started = false;
        stall_recoveries = 0;
        same_ladder_taps = 0;
        ladder_spinning = false;
        ladder_anchor.clear();
        ladder_state.clear();
        battle_fail_times = 0;
        combat_touch_only = false;
        combat_touch_stage = 0;
        battle_visible_latched = false;
        resetMirrorRunState();
        tap_counts.clear();
        theme_packs_loaded = false;
        state = "START";
        enkephalin.reset();
        gate.reset();
        last_progress_ms = nowMs();

        // Stage cursors per task live in the same `stage` field; each pipeline
        // names its own constants (see the enum blocks below).
        if (task_id == "daily_exp") stage = kExpLobby;
        else if (task_id == "daily_thread") stage = kThreadLobby;
        else if (task_id == "daily_rewards") stage = kRewardLobby;
        else if (task_id == "mirror_dungeon") {
            loadThemePacks(hard_mode);
            const std::string res_dir = anchors.resourceDir().empty()
                                            ? AnchorEngine::defaultResourceDir()
                                            : anchors.resourceDir();
            shop_controller.loadRules(res_dir);
        }
        else if (task_id == "daily_enkephalin" || task_id == "daily_enkephalin_dry" ||
                 task_id == "daily_enkephalin_live") {
            stage = 0;
        }

        report("TASK_START", taskStatusJson(task_id, state, index,
                                            static_cast<int>(queue.size()),
                                            "task started"));
    }

    /// Per-map-page road bookkeeping: which of the three bus-anchored roads
    /// were tried, the pending `enter_assets` wait and the bus-miss recovery.
    void resetMapRoadState() {
        map_tried_roads_mask = 0;
        map_pending_road = -1;
        map_have_bus_pos = false;
        map_last_bus_x = 0;
        map_last_bus_y = 0;
        map_bus_misses = 0;
        map_drag_prev_bus_x = 0;
        map_drag_prev_bus_y = 0;
        map_drag_prev_valid = false;
        map_drag_stalls = 0;
        map_camera_edge = false;
        map_pending_boss = false;
        map_boss_tried = false;
        map_pending_bus_click = false;
        map_bus_click_tried = false;
    }

    /// Fresh Mirror Dungeon run: the team / starlight / initial-gift latches all
    /// restart, because run `N` uses a different preset (upstream re-runs
    /// `select_mirror_team()` + `enter_mir_with_star()` for every run).
    void resetMirrorRunState() {
        team_selected = false;
        team_select_step = 0;
        team_scroll_pages_done = 0;
        team_reset_swipes_left = 0;
        mirror_clean_step = 0;
        mirror_sinners_applied = false;
        mirror_sinner_cursor = 0;
        starlight_convert_synced = false;
        starlight_all_tapped = false;
        starlight_level_tapped = false;
        starlight_cursor = 0;
        starlight_plus_pending = false;
        starlight_enter_tapped = false;
        init_gift_archetype_tapped = false;
        init_gift_observe_synced = false;
        init_gift_scrolled = false;
        init_gift_order_cursor = 0;
        init_gift_confirm_taps = 0;
        init_gift_retries_used = 0;
        init_gift_tab_misses = 0;
        theme_pack_difficulty_checked = false;
        theme_pack_drag_tries = 0;
        theme_pack_refresh_miss = 0;
        shop_controller.resetVisit();
        // Reward page / floor / map / event per-run state.
        mirror_reward_stage = 0;
        mirror_reward_retry_at_ms = 0;
        reward_claimed_latched = false;
        reward_clear_latched = false;
        mirror_reward_confirm_taps = 0;
        mirror_reward_acquired_taps = 0;
        mirror_reward_finish_taps = 0;
        mirror_reward_claim_taps = 0;
        mirror_reward_claim_at_ms = 0;
        mirror_floor = 0;
        floor_detect_failed = false;
        pack_page_active = false;
        mirror_floor_setting_misses = 0;
        floor_detect_step = 0;
        hard_mode = config.hard_mirror;
        hard_reward_eligible = config.hard_mirror;
        reward_card_stage = 0;
        reward_card_empty_waits = 0;
        reward_card_retry_at_ms = 0;
        acquire_gifts_picked = 0;
        acquire_gift_select_taps = 0;
        acquire_gift_page_active = false;
        acquire_gift_wait_ticks = 0;
        map_nodes.clear();
        map_nodes_scanned = false;
        map_camera_drags = 0;
        map_tapped_pending_enter = false;
        map_enter_retries = 0;
        map_dpad_direction = 0;
        resetMapRoadState();
        battle_visible_latched = false;
        combat_touch_stage = 0;
        battle_fail_times = 0;
        event_sinner_offset = 0;
        event_action_ms = 0;
        resetEventChoiceCycle();
    }

    TaskStep advanceBatch(TaskStep /*step*/) {
        if (index + 1 < static_cast<int>(queue.size())) {
            ++index;
            beginTask(queue[static_cast<std::size_t>(index)]);
            TaskStep next = beginStep("batch", "BATCH_NEXT");
            next.task = task;
            next.outcome = TaskOutcome::Working;
            next.message = "advancing to the next batch task";
            state = next.state;
            last_message = next.message;
            report("BATCH_PROGRESS",
                   taskStatusJson(task, "BATCH_PROGRESS", index,
                                  static_cast<int>(queue.size()),
                                  "previous task finished"));
            return next;
        }

        running = false;
        TaskStep finished = beginStep("done", "ALL_TASKS_DONE");
        finished.outcome = TaskOutcome::Done;
        finished.message = "all tasks done";
        state = finished.state;
        last_message = finished.message;
        report("ALL_TASKS_DONE",
               taskStatusJson(task, "ALL_TASKS_DONE", index,
                              static_cast<int>(queue.size()), "batch finished"));
        return finished;
    }

    // Stage constants (per pipeline; the cursor is shared).
    enum ExpStage {
        kExpLobby = 0, kExpDrive, kExpLux, kExpPick, kExpTeam, kExpCombat, kExpBack
    };
    enum ThreadStage {
        kThreadLobby = 0, kThreadDrive, kThreadLux, kThreadEnter, kThreadPick,
        kThreadTeam, kThreadCombat, kThreadBack
    };
    enum RewardStage {
        kRewardLobby = 0, kRewardMail, kRewardMailClaim, kRewardSeason, kRewardPass,
        kRewardPassCoins, kRewardPassClaim, kRewardBack
    };

    TaskStep last_combat_step;
};

// ---------------------------------------------------------------------------
// TaskRunner
// ---------------------------------------------------------------------------

TaskRunner::TaskRunner(AnchorEngine& anchors, IDeviceBridge& bridge,
                       IEventSink* sink)
    : impl_(std::make_unique<Impl>(anchors, bridge, sink)) {}

TaskRunner::~TaskRunner() = default;

bool TaskRunner::startWithJson(const std::string& task_id, std::string_view config_json,
                               std::string* error) {
    TaskConfig config;
    if (error != nullptr) error->clear();
    int reward_cards_select = 0;
    const std::string_view body = config_json;
    if (!body.empty()) {
        std::string parse_error;
        config = TaskConfig::fromJson(body, &parse_error);
        if (!parse_error.empty()) {
            if (error != nullptr) *error = parse_error;
            return false;
        }
        // `reward_cards_select` (0..3) is consumed by the task engine only; it
        // is not part of `TaskConfig`, so read it straight from the app JSON.
        const jsonlite::Value root = jsonlite::parse(body, nullptr);
        if (const jsonlite::Value* select = root.find("reward_cards_select");
            select != nullptr && select->isNumber()) {
            reward_cards_select = std::clamp(
                static_cast<int>(select->asNumber(0.0)), 0, 3);
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->reward_cards_select = reward_cards_select;
    }
    return start(task_id, config);
}

bool TaskRunner::start(const std::string& task_id, const TaskConfig& config) {
    std::lock_guard<std::mutex> lock(impl_->mutex);

    TaskConfig effective = config;
    // `daily_enkephalin_dry` is the plan-only spelling of the enkephalin task.
    if (task_id == "daily_enkephalin_dry") effective.dry_run = true;

    std::vector<std::string> queue = parseTaskQueue(task_id);
    if (queue.empty()) {
        if (impl_->sink != nullptr) {
            impl_->sink->onError(ErrorCode::StateViolation,
                                 "empty task id", true);
        }
        return false;
    }

    // `auto` is the upstream "daily loop": expand it (wherever it appears) into
    // every daily task the config enables.
    if (std::find(queue.begin(), queue.end(), std::string("auto")) != queue.end()) {
        std::vector<std::string> resolved;
        resolved.reserve(queue.size() + 4);
        auto append_auto = [&resolved, &effective] {
            resolved.emplace_back("daily_enkephalin");
            if (effective.exp_count > 0) resolved.emplace_back("daily_exp");
            if (effective.thread_count > 0) resolved.emplace_back("daily_thread");
            if (effective.claim_mission_reward || effective.claim_pass_reward ||
                effective.claim_mail_reward) {
                resolved.emplace_back("daily_rewards");
            }
        };
        for (const std::string& queued : queue) {
            if (queued == "auto") {
                append_auto();
            } else {
                resolved.push_back(queued);
            }
        }
        queue = std::move(resolved);
    }

    for (const std::string& queued : queue) {
        if (!isKnownTaskId(queued)) {
            if (impl_->sink != nullptr) {
                impl_->sink->onError(ErrorCode::StateViolation,
                                     "unknown task id: " + queued, true);
            }
            return false;
        }
    }

    impl_->config = effective;
    impl_->gate.setCooldownMs(effective.tap_cooldown_ms);
    impl_->queue = std::move(queue);
    impl_->index = 0;
    impl_->running = true;
    impl_->started_ms = impl_->nowMs();
    impl_->beginTask(impl_->queue.front());
    return true;
}

void TaskRunner::stop() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->running = false;
    impl_->state = "STOPPED";
}

bool TaskRunner::running() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->running;
}

std::string TaskRunner::activeTask() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->task;
}

int TaskRunner::batchIndex() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->index;
}

int TaskRunner::batchSize() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return static_cast<int>(impl_->queue.size());
}

std::vector<std::string> TaskRunner::batchQueue() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->queue;
}

const TaskConfig& TaskRunner::config() const { return impl_->config; }

void TaskRunner::setOcrEngine(OcrEngine* ocr) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ocr = ocr;
}

void TaskRunner::setAnchorSource(const TaskAnchorSource* source) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->anchor_source = source;
}

void TaskRunner::setClock(std::function<int64_t()> now_ms) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->clock = std::move(now_ms);
}

void TaskRunner::setCooldownMs(int cooldown_ms) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->config.tap_cooldown_ms = cooldown_ms;
    impl_->gate.setCooldownMs(cooldown_ms);
}

TaskStep TaskRunner::step(const FrameView& frame) {
    std::lock_guard<std::mutex> lock(impl_->mutex);

    TaskStep step = impl_->beginStep("idle", impl_->state);
    if (!impl_->running) {
        step.outcome = TaskOutcome::Done;
        step.message = "task runner is not running";
        return step;
    }

    const int64_t now = impl_->nowMs();

    // ---- stall watchdog -------------------------------------------------
    const int64_t stall_ms =
        static_cast<int64_t>(std::max(10, impl_->config.stall_timeout_sec)) * 1000;
    if (now - impl_->last_progress_ms > stall_ms) {
        // Recover before failing: relaunch the game, hold the tap gate for the
        // cold-start animation and give the pipeline a fresh clock. Two of these
        // per batch task, and never for `daily_rewards` (its screens are all
        // in-game; a relaunch there only loses the mail/pass state).
        if (impl_->stall_recoveries < kStallRecoveryLimit &&
            impl_->task != "daily_rewards") {
            ++impl_->stall_recoveries;
            impl_->bridge.launchGame(impl_->config.game_package);
            impl_->gate.noteTap(now, 10000);
            impl_->last_progress_ms = now;
            impl_->report("STALL_RECOVERY",
                          taskStatusJson(impl_->task, "STALL_RECOVERY",
                                         impl_->index,
                                         static_cast<int>(impl_->queue.size()),
                                         "relaunching the game after a stall"));
            step = impl_->beginStep("wait", "STALL_RECOVERY");
            step.wait_ms = 10000;
            step.message = "task stalled; relaunching " + impl_->config.game_package;
            step.anchor = "stall_recovery";
            impl_->state = step.state;
            impl_->last_message = step.message;
            step.cooldown_remaining_ms = impl_->gate.remainingMs(now);
            return step;
        }
        impl_->running = false;
        step = impl_->failedStep("task stalled for " +
                                 std::to_string(now - impl_->last_progress_ms) +
                                 " ms (no state change)");
        impl_->state = step.state;
        return step;
    }

    // ---- post-tap cooldown ----------------------------------------------
    if (!impl_->gate.ready(now)) {
        step = impl_->waitStep("COOLDOWN", 120, "tap cooldown: waiting for the UI");
        return step;
    }

    const std::string& task = impl_->task;

    // ---- global exception guard -----------------------------------------
    // The enkephalin pipeline owns step 0 itself (it needs the ladder latches),
    // and `observe` must never inject input at all.
    const bool acting_pipeline = task == "daily_exp" || task == "daily_thread" ||
                                 task == "daily_rewards" || task == "mirror_dungeon";
    if (acting_pipeline && impl_->handleGuards(frame, step)) return step;

    // ---- dispatch --------------------------------------------------------
    if (task == "daily_enkephalin" || task == "daily_enkephalin_dry" ||
        task == "daily_enkephalin_live") {
        step = impl_->runEnkephalin(frame);
    } else if (task == "daily_exp") {
        step = impl_->runExp(frame);
    } else if (task == "daily_thread") {
        step = impl_->runThread(frame);
    } else if (task == "daily_rewards") {
        step = impl_->runRewards(frame);
    } else if (task == "mirror_dungeon") {
        step = impl_->runMirror(frame);
    } else if (task == "observe") {
        step = impl_->runObserve(frame);
    } else if (task == "auto") {
        step = impl_->runAuto(frame);
    } else {
        step = impl_->failedStep("unsupported task id: " + task);
    }

    if (step.outcome == TaskOutcome::Done) {
        step = impl_->advanceBatch(step);
    }

    // ---- search-window escalation bookkeeping ---------------------------
    // Any match or injected input is progress (back to the fast clam window);
    // a frame that yielded nothing increments the idle counter so the next
    // probes widen to `normal` and then to the whole frame.
    if (impl_->running) {
        if (step.tapped || step.matched) {
            impl_->idle_ticks = 0;
        } else if (step.action == "wait" || step.action == "idle") {
            impl_->idle_ticks = std::min(impl_->idle_ticks + 1, 1000);
        }
    }
    return step;
}

std::string TaskRunner::themePackPrefsJson() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::string json = "{";
    json += jsonlite::member("count", std::to_string(impl_->theme_pack_prefs.size())) +
            ",";
    json += jsonlite::member("preferred_thresholds",
                             std::to_string(impl_->preferred_thresholds)) +
            ",";
    json += jsonlite::member("loaded", jsonlite::boolean(impl_->theme_packs_loaded)) +
            ",";
    json += "\"prefs\":[";
    for (std::size_t i = 0; i < impl_->theme_pack_prefs.size(); ++i) {
        if (i != 0) json += ",";
        json += jsonlite::quote(impl_->theme_pack_prefs[i].first + ":" +
                                std::to_string(impl_->theme_pack_prefs[i].second));
    }
    json += "]}";
    return json;
}

std::string TaskRunner::statusJson() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::string json = taskStatusJson(impl_->task, impl_->state, impl_->index,
                                      static_cast<int>(impl_->queue.size()),
                                      impl_->last_message);
    json.pop_back();  // drop the closing brace to add the flags
    json += ",";
    json += jsonlite::member("running", jsonlite::boolean(impl_->running)) + ",";
    json += jsonlite::member("completed", std::to_string(impl_->completed)) + ",";
    json += jsonlite::member("cooldown_ms", std::to_string(impl_->gate.cooldownMs())) +
            ",";
    json += jsonlite::member("dry_run", jsonlite::boolean(impl_->config.dry_run));
    json += "}";
    return json;
}

}  // namespace aalc
