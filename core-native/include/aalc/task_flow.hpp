// AALC-Android — pure, pixel-free task-flow primitives (RFC-001 §6.4).
//
// Everything in this header is deliberately free of frames, OpenCV and Android:
// it is the *decision* half of the task engine, so the host CTest suite can
// prove the tricky parts (tap cooldown, the Enkephalin->Module state machine,
// `batch:` parsing, config parsing) without a phone or a GPU.
//
//   TapGate                 monotonic cooldown gate in front of every real tap
//   EnkephalinStateMachine  upstream AALC's `make_enkephalin_module` ladder
//   TaskConfig              `configJson` (the app's AalcConfig encoding)
//   parseTaskQueue          `batch:id1,id2,...` -> ordered task list
//
// The rules encoded here are the ones the live phone logcat proved necessary:
// after every tap the UI needs time to animate/open, and while *any* enkephalin
// panel anchor is visible the lobby module button must never be tapped again
// (that was the infinite-tap loop).

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "aalc/json_lite.hpp"

namespace aalc {

/// Monotonic millisecond clock used by the cooldown gate and the stall watchdog.
/// Never repeats and never jumps backwards, so time differences are always valid.
[[nodiscard]] inline int64_t steadyNowMs() {
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point origin = Clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() -
                                                                origin)
        .count();
}

/// Default post-tap cooldown: AALC's own loops idle ~700-900 ms after an input.
inline constexpr int kDefaultTapCooldownMs = 750;

/// Cooldown gate. One instance per driver loop; `noteTap` must be called for
/// every *real* injected tap (planned/dry-run taps must NOT call it, so a dry
/// run keeps one decision per frame).
class TapGate {
public:
    explicit TapGate(int cooldown_ms = kDefaultTapCooldownMs)
        : cooldown_ms_(cooldown_ms < 0 ? 0 : cooldown_ms) {}

    [[nodiscard]] int cooldownMs() const noexcept { return cooldown_ms_; }

    void setCooldownMs(int cooldown_ms) noexcept {
        cooldown_ms_ = cooldown_ms < 0 ? 0 : cooldown_ms;
    }

    /// True when the next input may be injected at `now_ms`.
    [[nodiscard]] bool ready(int64_t now_ms) const noexcept {
        return now_ms >= next_allowed_ms_;
    }

    /// Milliseconds still to wait (0 when ready).
    [[nodiscard]] int64_t remainingMs(int64_t now_ms) const noexcept {
        return now_ms >= next_allowed_ms_ ? 0 : next_allowed_ms_ - now_ms;
    }

    /// Blocks the gate for `max(cooldown, extra_delay_ms)` from `now_ms`.
    /// `extra_delay_ms` is the per-action settle time the state machine asked
    /// for (e.g. 600 ms after "all in", 900 ms after opening a dialog).
    void noteTap(int64_t now_ms, int extra_delay_ms = 0) noexcept {
        const int delay = std::max(cooldown_ms_, extra_delay_ms < 0 ? 0 : extra_delay_ms);
        next_allowed_ms_ = now_ms + delay;
    }

    /// Blocks the gate without a tap (e.g. a long "connecting" screen).
    void hold(int64_t now_ms, int delay_ms) noexcept {
        const int delay = delay_ms < 0 ? 0 : delay_ms;
        next_allowed_ms_ = std::max(next_allowed_ms_, now_ms + delay);
    }

    void reset() noexcept { next_allowed_ms_ = 0; }

    [[nodiscard]] int64_t nextAllowedMs() const noexcept { return next_allowed_ms_; }

private:
    int cooldown_ms_ = kDefaultTapCooldownMs;
    int64_t next_allowed_ms_ = 0;
};

// ---------------------------------------------------------------------------
// Enkephalin -> Module
// ---------------------------------------------------------------------------

/// Thresholds the enkephalin ladder uses (upstream AALC's, tightened here).
inline constexpr float kEnkephalinPanelThreshold = 0.75f;
/// Upstream `make_enkephalin_module.py:90,140` matches the cancel button with
/// its own lower threshold (0.70), which keeps the dialog dismissible even when
/// the rest of the panel scores weaker.
inline constexpr float kEnkephalinCancelThreshold = 0.70f;
inline constexpr float kEnkephalinBoxThreshold = 0.72f;

/// One frame's worth of already-matched facts. The task runner fills this in
/// from `AnchorEngine::matchBestVariant`; tests fill it in by hand.
struct EnkephalinObservation {
    /// `base/connecting_assets` / `base/waiting_assets` visible: wait only.
    bool guard_wait = false;
    /// A recoverable dialog (`base/retry`, `base/update_close_assets`, ...) is
    /// visible and should be tapped away.
    bool guard_tap = false;
    int guard_x = 0;
    int guard_y = 0;
    std::string guard_anchor;

    /// Best correlation score per panel anchor (-1 = not found in manifest).
    float all_in_score = -1.0f;
    float confirm_score = -1.0f;
    float cancel_score = -1.0f;
    float use_lunacy_score = -1.0f;
    float box_score = -1.0f;

    int all_in_x = 0;
    int all_in_y = 0;
    int confirm_x = 0;
    int confirm_y = 0;
    int cancel_x = 0;
    int cancel_y = 0;
    int use_lunacy_x = 0;
    int use_lunacy_y = 0;
    int box_x = 0;
    int box_y = 0;

    float panel_threshold = kEnkephalinPanelThreshold;
    /// The cancel button uses upstream's own, lower threshold (0.70).
    float cancel_threshold = kEnkephalinCancelThreshold;
    float box_threshold = kEnkephalinBoxThreshold;

    /// The dialog is open when any of its anchors is visible. This is the
    /// safety interlock that stops the lobby button being tapped again.
    [[nodiscard]] bool panelOpen() const noexcept {
        return all_in_score >= panel_threshold ||
               confirm_score >= panel_threshold ||
               cancel_score >= cancel_threshold ||
               use_lunacy_score >= panel_threshold;
    }

    [[nodiscard]] bool boxVisible() const noexcept {
        return box_score >= box_threshold;
    }
};

/// One decision, and how long the UI needs to settle before the next one.
struct EnkephalinDecision {
    enum class Action { Idle, Wait, Tap, Done };

    Action action = Action::Idle;
    std::string state = "LOBBY";  ///< GUARD | PANEL | LOBBY | DONE
    std::string anchor;           ///< manifest id that drove the decision
    std::string message;
    int x = 0;
    int y = 0;
    /// Minimum settle time after this decision (ms). 0 for Wait/Idle.
    int wait_ms = 0;
};

/// Upstream AALC's `LOBBY -> ENKEPHALIN->MODULE` ladder, with the two flags that
/// keep it from looping:
///
///   * `all_in_cliked` / `confirm_clicked` are latched inside the dialog, so
///     each button is tapped at most once per run.
///   * the lobby module button is only considered while the panel is closed
///     *and* nothing has been clicked yet.
class EnkephalinStateMachine {
public:
    [[nodiscard]] EnkephalinDecision decide(const EnkephalinObservation& obs);
    void reset() noexcept;
    [[nodiscard]] bool allInClicked() const noexcept { return all_in_clicked_; }
    [[nodiscard]] bool confirmClicked() const noexcept { return confirm_clicked_; }
    [[nodiscard]] bool done() const noexcept { return done_; }

private:
    bool all_in_clicked_ = false;
    bool confirm_clicked_ = false;
    bool done_ = false;
    /// Consecutive ticks the panel was open but no ladder step matched. After
    /// three, the stall watchdog taps cancel/a blank corner (or finishes) so an
    /// unrecognised dialog can never soft-lock until the batch is killed.
    int panel_idle_ticks_ = 0;
};

// ---------------------------------------------------------------------------
// Config / task queue
// ---------------------------------------------------------------------------

/// One Mirror Dungeon team preset from the app's `teams_active_queue`.
///
/// Upstream AALC keeps a list of team presets and runs Mirror Dungeon run `N`
/// with preset `N % len(presets)`, so one queue covers `set_mirror_count` runs
/// without touching the app. Every field here has a compiled default so a
/// partial (or older) app config can never break the pipeline.
struct MirrorTeamConfig {
    bool enabled = true;
    int team_number = 1;             ///< 1..40 (left-panel team list)
    int archetype = 0;               ///< 0..9: burn..blunt (starting E.G.O tab)
    std::vector<int> sinners_order;  ///< 1..12; empty = keep the game's team
    /// Per-card starlight level: 0 = off, 1 = base, 2 = `+`, 3 = `++`.
    std::array<int, 10> starlight_bonuses = {1, 1, 1, 1, 0, 0, 0, 0, 0, 0};
    bool use_starlight = false;      ///< `true` keeps the stars as starlight
    /// 0..9 gifted archetype override (`opening_items_system` in the app JSON).
    /// It is an *override*: `openingItemsSystem()` resolves `-1` (key omitted,
    /// or stock `AalcConfig`'s empty string) to `archetype`, exactly like
    /// upstream `mirror.py:907-909` (`team_system = self.system` unless the
    /// starting-gift system is explicitly set).
    int opening_items_system = -1;
    /// Legacy integer preset `opening_items_select` (0..5), kept for older app
    /// builds: upstream `start_gift` permutations
    /// `{1,2,3},{1,3,2},{2,1,3},{2,3,1},{3,1,2},{3,2,1}`. `0` also means
    /// "not set", because `{1,2,3}` is the compiled default order anyway.
    int opening_items_order = 0;
    /// The actual gift priority, one row number (1..3) per pick. The app sends
    /// `"opening_items_order": [1, 2, 3]` (a JSON array) — that form wins; the
    /// integer preset above is only the fallback for legacy configs.
    std::vector<int> opening_items_order_list = {1, 2, 3};
    bool observe_ego_gift = false;
    bool shop_heal = true;
    bool shop_buy = true;
    bool shop_fuse = true;
    bool shop_sell = true;
    bool shop_enhance = true;
    /// `ignore_shop[floor-1]` = skip the shop on that floor (1..5).
    std::array<bool, 5> ignore_shop = {false, false, false, false, false};
    bool avoid_skill_3 = false;
    bool defense_first_round = false;
    int normal_to_hard_floor = 0;    ///< 0 = never switch to hard mid-run
    /// `shop_strategy` (upstream `config.yaml`): 0 = never fuse, 1 = normal
    /// fusion, 2 = aggressive only. `aggressive_fusion_only` / `shop_fuse` are
    /// the legacy spellings and are folded into this value at parse time.
    int shop_strategy = 1;
    bool aggressive_fusion_only = false;
    bool keep_archetype_gifts = true;
    int max_keyword_refresh = 1;     ///< 0..10 targeted refresh budget
    int max_normal_refresh = 1;      ///< 0..10 normal refresh budget
    bool skill_replace_enabled = false;
    /// 0 = "1→3", 1 = "2→3", 2 = "1→2", 3 = "全换3" (replace everything).
    int skill_replace_mode = 0;
    /// Archetype indices (0..9) whose gifts are discarded after a shop visit.
    std::vector<int> discard_gift_archetypes;
    bool reselect_team_every_floor = false;
    bool prioritize_skill_3 = false;

    /// Upstream `all_systems[archetype]` name (the `mirror/road_to_mir/`
    /// `"<name>_gift_assets"` E.G.O gift tab id suffix).
    [[nodiscard]] static std::string_view archetypeName(int archetype) noexcept;

    /// Starting E.G.O gift archetype: the explicit `opening_items_system`
    /// override when set (0..9), otherwise `archetype` (upstream
    /// `mirror.py:907-909`).
    [[nodiscard]] int openingItemsSystem() const noexcept {
        return opening_items_system >= 0 && opening_items_system < 10
                   ? opening_items_system
                   : archetype;
    }

    /// Gift row order the selection loop walks (upstream `start_gift[...]`
    /// unless the app sent an explicit array). Always three valid rows.
    [[nodiscard]] const std::vector<int>& giftOrder() const noexcept;
};

/// `TaskConfig::preferred_thresholds` sentinel: the app's `AalcConfig` default
/// slider value (0) is meaningful, so absence needs its own marker.
inline constexpr int kPreferredThresholdsUnset = -1000;

/// The slice of the app's `AalcConfig` JSON the native task engine consumes.
/// Unknown keys are ignored on purpose: the app owns the schema.
struct TaskConfig {
    // daily
    int exp_count = 1;
    int thread_count = 1;
    int daily_teams = 1;  ///< 1..40 (left-panel battle team list)
    bool use_continuous_combat = true;
    int continuous_combat_count = 1;
    int lunacy_refresh_count = 0;
    /// Upstream `not_skip_whitegossypium`: do not skip the white-gossypium
    /// (EXP luxcavation) battle animation/confirm.
    bool not_skip_whitegossypium = false;
    /// Upstream `select_team_by_order`: pick battle teams by their left-panel
    /// order instead of their custom remark/name.
    bool select_team_by_order = true;

    // rewards
    bool claim_mail_reward = false;
    bool claim_mission_reward = true;
    bool claim_pass_reward = true;

    // mirror dungeon
    int mirror_count = 1;
    bool hard_mirror = false;
    bool floor_3_exit = false;
    bool infinite_dungeons = false;
    bool no_weekly_bonuses = false;
    bool hard_mirror_single_bonuses = false;
    bool save_rewards = false;
    std::string floor_5_event_pack_mode = "skip";
    bool fight_to_last_man = false;
    bool mirror_keyboard_navigation = false;
    bool mirror_keyboard_simple_pathfinding = false;
    bool observe_ego_gift = true;
    bool shop_heal = true;
    bool shop_buy = true;

    // runtime
    bool dry_run = false;
    /// Android package the task engine drives (the app's `game_package`).
    std::string game_package = "com.ProjectMoon.LimbusCompany";
    /// Frame cadence in ms (`screenshot_interval`, clamped 100..5000).
    int screenshot_interval_ms = 500;
    int tap_cooldown_ms = kDefaultTapCooldownMs;
    int stall_timeout_sec = 180;
    bool release_node_detector = true;
    bool theme_pack_fallback_drag = true;
    std::vector<std::string> theme_pack_weights;  ///< "id:weight" pairs, ordered
    /// The app's `preferred_thresholds` slider (-2..5). `INT_MIN` = "the app
    /// did not send one", so `theme_pack_list.json`'s own value can still apply.
    int preferred_thresholds = kPreferredThresholdsUnset;

    /// Mirror Dungeon team presets, in the app's queue order (`enabled == false`
    /// entries are dropped). Empty = the pipeline's compiled defaults.
    std::vector<MirrorTeamConfig> mirror_teams;

    /// The preset run `completed` uses (wraps around the queue).
    [[nodiscard]] const MirrorTeamConfig& mirrorTeamFor(int completed) const;

    /// Parses the app's `configJson`. Never throws; bad values keep defaults.
    [[nodiscard]] static TaskConfig fromJson(std::string_view json,
                                             std::string* error = nullptr);
};

/// Task ids the runner understands.
[[nodiscard]] bool isKnownTaskId(std::string_view task_id);

/// Parses a task id into the ordered list it requests.
///
///   "daily_exp"                             -> {"daily_exp"}
///   "batch:daily_enkephalin,daily_exp"      -> {"daily_enkephalin", "daily_exp"}
///   "daily_exp" (with batch prefix, spaces) -> trimmed, unknown ids kept so the
///                                              runner can report them
[[nodiscard]] std::vector<std::string> parseTaskQueue(std::string_view task_id);

/// Stable, allocation-light status document (`{"task":"...","state":"...",...}`).
[[nodiscard]] std::string taskStatusJson(std::string_view task_id,
                                         std::string_view state,
                                         int batch_index,
                                         int batch_size,
                                         std::string_view message);

}  // namespace aalc
