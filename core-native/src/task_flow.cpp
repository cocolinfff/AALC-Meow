// AALC-Android — pure task-flow primitives (see aalc/task_flow.hpp).

#include "aalc/task_flow.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <iterator>
#include <utility>

namespace aalc {
namespace {

[[nodiscard]] std::string_view trimView(std::string_view text) {
    while (!text.empty() &&
           std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() &&
           std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return text;
}

[[nodiscard]] int clampInt(int value, int lo, int hi) noexcept {
    return value < lo ? lo : (value > hi ? hi : value);
}

/// First member of `keys` that exists and is a number, clamped to `[lo, hi]`.
[[nodiscard]] int objectInt(const jsonlite::Value& object,
                            std::initializer_list<std::string_view> keys,
                            int fallback, int lo, int hi) {
    for (std::string_view key : keys) {
        const jsonlite::Value* value = object.find(key);
        if (value == nullptr || !value->isNumber()) continue;
        return clampInt(
            static_cast<int>(value->asNumber(static_cast<double>(fallback))), lo, hi);
    }
    return clampInt(fallback, lo, hi);
}

/// First member of `keys` that exists and is a boolean (else `fallback`).
[[nodiscard]] bool objectBool(const jsonlite::Value& object,
                              std::initializer_list<std::string_view> keys,
                              bool fallback) {
    for (std::string_view key : keys) {
        const jsonlite::Value* value = object.find(key);
        if (value == nullptr || !value->isBool()) continue;
        return value->asBool(fallback);
    }
    return fallback;
}

/// Numeric array -> clamped ints (non-numeric items are skipped).
[[nodiscard]] std::vector<int> intList(const jsonlite::Value* value, int lo, int hi,
                                       std::size_t limit) {
    std::vector<int> out;
    if (value == nullptr || !value->isArray()) return out;
    const std::size_t count = std::min(value->size(), limit);
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const jsonlite::Value& item = value->at(i);
        if (!item.isNumber()) continue;
        out.push_back(
            clampInt(static_cast<int>(item.asNumber(0.0)), lo, hi));
    }
    return out;
}

/// The app's `AalcCatalog.ARCHETYPES` order (0..9), Chinese spellings first,
/// then the upstream English names. Used to decode `discard_gift_archetypes`,
/// which the app sends as a string array but older configs send as ints.
[[nodiscard]] int archetypeIndex(std::string_view name) {
    static constexpr std::string_view kCn[10] = {
        "燃烧", "流血", "震颤", "破裂", "呼吸",
        "沉沦", "充能", "斩击", "穿刺", "打击"};
    static constexpr std::string_view kEn[10] = {
        "burn", "bleed", "tremor", "rupture", "poise",
        "sinking", "charge", "slash", "pierce", "blunt"};
    for (int i = 0; i < 10; ++i) {
        if (name == kCn[i] || name == kEn[i]) return i;
    }
    return -1;
}

/// `discard_gift_archetypes`: int array (0..9) or string array (CN/EN names).
[[nodiscard]] std::vector<int> archetypeList(const jsonlite::Value* value) {
    std::vector<int> out;
    if (value == nullptr || !value->isArray()) return out;
    out.reserve(value->size());
    for (std::size_t i = 0; i < value->size(); ++i) {
        const jsonlite::Value& item = value->at(i);
        int index = -1;
        if (item.isNumber()) {
            index = clampInt(static_cast<int>(item.asNumber(-1.0)), 0, 9);
        } else if (item.isString()) {
            index = archetypeIndex(item.asString());
        }
        if (index < 0) continue;
        if (std::find(out.begin(), out.end(), index) == out.end()) {
            out.push_back(index);
        }
    }
    return out;
}

/// One `teams_active_queue` entry (see `MirrorTeamConfig`).
[[nodiscard]] MirrorTeamConfig parseMirrorTeam(const jsonlite::Value& team) {
    MirrorTeamConfig entry;
    entry.enabled = objectBool(team, {"enabled"}, entry.enabled);
    entry.team_number = objectInt(team, {"team_number"}, entry.team_number, 1, 40);
    entry.archetype = objectInt(team, {"archetype"}, entry.archetype, 0, 9);
    entry.sinners_order = intList(team.find("sinners_order"), 1, 12, 12);

    if (const jsonlite::Value* bonuses = team.find("starlight_bonuses");
        bonuses != nullptr && bonuses->isArray()) {
        // A short array keeps the compiled defaults for the missing cards; an
        // explicit 0 turns that card off.
        const std::size_t count = std::min<std::size_t>(bonuses->size(), 10);
        for (std::size_t i = 0; i < count; ++i) {
            const jsonlite::Value& item = bonuses->at(i);
            if (!item.isNumber()) continue;
            entry.starlight_bonuses[i] =
                clampInt(static_cast<int>(item.asNumber(0.0)), 0, 3);
        }
    }

    entry.use_starlight = objectBool(team, {"use_starlight"}, entry.use_starlight);
    // `opening_items_system` is an *override* of `archetype`; the app encodes a
    // stock team's "no override" as `""` (AalcConfig.startingGiftArchetype) and
    // `ConfigRepository.encodeTeam` maps that back to index 0. Keep `-1` when the
    // value is textual/absent so `openingItemsSystem()` falls back to `archetype`.
    if (const jsonlite::Value* sys = team.find("opening_items_system");
        sys != nullptr) {
        if (sys->isNumber()) {
            entry.opening_items_system =
                clampInt(static_cast<int>(sys->asNumber(0.0)), 0, 9);
        } else {
            entry.opening_items_system = -1;
        }
    } else if (const jsonlite::Value* sys = team.find("starting_gift_archetype");
               sys != nullptr && sys->isNumber()) {
        entry.opening_items_system =
            clampInt(static_cast<int>(sys->asNumber(0.0)), 0, 9);
    }

    // Gift priority: the app sends a JSON array (`[1, 2, 3]`, a permutation of
    // the three rows); legacy configs send the upstream integer preset whose
    // `start_gift` permutation is applied here. An absent key keeps the default
    // order. `intList(..., 1, 3, 3)` clamps every row to 1..3 (the app may send
    // one or two rows when the user deselects a slot).
    entry.opening_items_order_list = {1, 2, 3};
    for (const char* key : {"opening_items_order", "starting_gift_order"}) {
        const jsonlite::Value* order = team.find(key);
        if (order == nullptr) continue;
        if (order->isArray()) {
            std::vector<int> rows = intList(order, 1, 3, 3);
            if (!rows.empty()) entry.opening_items_order_list = std::move(rows);
            break;
        }
        if (order->isNumber()) {
            // Upstream `start_gift` (tasks/__init__.py): identical permutations.
            static constexpr int kStartGift[6][3] = {
                {1, 2, 3}, {1, 3, 2}, {2, 1, 3},
                {2, 3, 1}, {3, 1, 2}, {3, 2, 1}};
            entry.opening_items_order =
                clampInt(static_cast<int>(order->asNumber(0.0)), 0, 5);
            entry.opening_items_order_list.assign(
                std::begin(kStartGift[entry.opening_items_order]),
                std::end(kStartGift[entry.opening_items_order]));
            break;
        }
    }
    entry.observe_ego_gift =
        objectBool(team, {"observe_ego_gift"}, entry.observe_ego_gift);
    entry.shop_heal = objectBool(team, {"shop_heal"}, entry.shop_heal);
    entry.shop_buy = objectBool(team, {"shop_buy"}, entry.shop_buy);
    entry.shop_fuse = objectBool(team, {"shop_fuse", "shop_fusion"}, entry.shop_fuse);
    entry.shop_sell = objectBool(team, {"shop_sell"}, entry.shop_sell);
    entry.shop_enhance =
        objectBool(team, {"shop_enhance"}, entry.shop_enhance);
    entry.avoid_skill_3 = objectBool(team, {"avoid_skill_3"}, entry.avoid_skill_3);
    entry.defense_first_round =
        objectBool(team, {"defense_first_round"}, entry.defense_first_round);
    entry.normal_to_hard_floor =
        objectInt(team, {"normal_to_hard_floor"}, entry.normal_to_hard_floor, 0, 99);

    // Shop strategy (`0=出售/no fuse, 1=合成/normal, 2=四级优先/aggressive`).
    // `aggressive_fusion_only` / `only_aggressive_fuse` and `shop_fuse` are the
    // legacy spellings: fold them in only when the modern key is absent, so an
    // older app build still lands on the right value.
    entry.aggressive_fusion_only =
        objectBool(team, {"aggressive_fusion_only", "only_aggressive_fuse", "only_aggressive_fusion"},
                   entry.aggressive_fusion_only);
    if (team.find("shop_strategy") != nullptr) {
        entry.shop_strategy = objectInt(team, {"shop_strategy"}, entry.shop_strategy, 0, 2);
    } else if (entry.aggressive_fusion_only) {
        entry.shop_strategy = 2;
    } else if (!entry.shop_fuse) {
        entry.shop_strategy = 0;
    }

    // `keep_archetype_gifts` / upstream `aggressive_save_systems`: keep the
    // gifts that belong to the team's own archetype.
    entry.keep_archetype_gifts =
        objectBool(team, {"keep_archetype_gifts", "aggressive_save_systems"},
                   entry.keep_archetype_gifts);
    entry.max_keyword_refresh =
        objectInt(team, {"max_keyword_refresh"}, entry.max_keyword_refresh, 0, 10);
    entry.max_normal_refresh =
        objectInt(team, {"max_normal_refresh"}, entry.max_normal_refresh, 0, 10);

    // Skill replacement: `skill_replacement_enabled` / `skill_replacement`
    // (upstream bool + int combo) and the mode as int (0..4) or its label
    // ("1→3", "2→3", "1→2", "全换3", "全换3（先2→3，再1→3）", ...).
    entry.skill_replace_enabled =
        objectBool(team, {"skill_replace_enabled", "skill_replacement"},
                   entry.skill_replace_enabled);
    for (const char* key : {"skill_replace_mode", "skill_replacement_mode"}) {
        const jsonlite::Value* mode = team.find(key);
        if (mode == nullptr) continue;
        if (mode->isNumber()) {
            entry.skill_replace_mode =
                clampInt(static_cast<int>(mode->asNumber(0.0)), 0, 4);
            break;
        }
        if (mode->isString()) {
            const std::string_view label = mode->asString();
            if (label.find("1→3") != std::string_view::npos &&
                label.find("全换") == std::string_view::npos) {
                entry.skill_replace_mode = 0;
            } else if (label.find("2→3") != std::string_view::npos &&
                       label.find("全换") == std::string_view::npos) {
                entry.skill_replace_mode = 1;
            } else if (label.find("1→2") != std::string_view::npos) {
                entry.skill_replace_mode = 2;
            } else if (label.find("全换") != std::string_view::npos) {
                // "全换3（先2→3，再1→3）" = 3, "全换3（先1→3，再2→3）" = 4.
                entry.skill_replace_mode =
                    label.find("先1") != std::string_view::npos ? 4 : 3;
            }
            break;
        }
    }

    entry.discard_gift_archetypes =
        archetypeList(team.find("discard_gift_archetypes"));
    entry.reselect_team_every_floor =
        objectBool(team, {"reselect_team_every_floor", "re_formation_each_floor"},
                   entry.reselect_team_every_floor);
    entry.prioritize_skill_3 =
        objectBool(team, {"prioritize_skill_3"}, entry.prioritize_skill_3);

    // `ignore_shop` is the app's 5-bool form; `ignored_shop_floors` is the
    // 1-based floor list both spellings decode to.
    if (const jsonlite::Value* ignore = team.find("ignore_shop");
        ignore != nullptr && ignore->isArray()) {
        const std::size_t count = std::min<std::size_t>(ignore->size(), 5);
        for (std::size_t i = 0; i < count; ++i) {
            const jsonlite::Value& item = ignore->at(i);
            if (item.isBool()) entry.ignore_shop[i] = item.asBool(false);
        }
    } else if (const jsonlite::Value* floors = team.find("ignored_shop_floors");
               floors != nullptr && floors->isArray()) {
        for (int floor : intList(floors, 1, 5, 5)) {
            entry.ignore_shop[static_cast<std::size_t>(floor - 1)] = true;
        }
    }
    return entry;
}

}  // namespace

// ---------------------------------------------------------------------------
// Enkephalin -> Module
// ---------------------------------------------------------------------------

void EnkephalinStateMachine::reset() noexcept {
    all_in_clicked_ = false;
    confirm_clicked_ = false;
    done_ = false;
    panel_idle_ticks_ = 0;
}

EnkephalinDecision EnkephalinStateMachine::decide(const EnkephalinObservation& obs) {
    EnkephalinDecision decision;

    if (done_) {
        decision.action = EnkephalinDecision::Action::Done;
        decision.state = "DONE";
        decision.message = "enkephalin flow already completed";
        return decision;
    }

    // ---- step 0: global guard -------------------------------------------
    if (obs.guard_wait) {
        decision.action = EnkephalinDecision::Action::Wait;
        decision.state = "GUARD";
        decision.anchor = obs.guard_anchor;
        decision.message = "global guard dialog is showing; waiting for it to clear";
        decision.wait_ms = 500;
        return decision;
    }
    if (obs.guard_tap) {
        decision.action = EnkephalinDecision::Action::Tap;
        decision.state = "GUARD";
        decision.anchor = obs.guard_anchor;
        decision.message = "tapping recoverable guard dialog";
        decision.x = obs.guard_x;
        decision.y = obs.guard_y;
        decision.wait_ms = 500;
        return decision;
    }

    const bool panel_open = obs.panelOpen();

    if (panel_open) {
        decision.state = "PANEL";

        // ---- step 1a: "all in" -----------------------------------------
        if (!all_in_clicked_ && obs.all_in_score >= obs.panel_threshold) {
            all_in_clicked_ = true;
            panel_idle_ticks_ = 0;
            decision.action = EnkephalinDecision::Action::Tap;
            decision.anchor = "enkephalin/all_in_assets";
            decision.message = "tap enkephalin all-in";
            decision.x = obs.all_in_x;
            decision.y = obs.all_in_y;
            decision.wait_ms = 600;
            return decision;
        }

        // ---- step 1b: confirm ------------------------------------------
        if (all_in_clicked_ && !confirm_clicked_ &&
            obs.confirm_score >= obs.panel_threshold) {
            confirm_clicked_ = true;
            panel_idle_ticks_ = 0;
            decision.action = EnkephalinDecision::Action::Tap;
            decision.anchor = "enkephalin/enkephalin_confirm_assets";
            decision.message = "tap enkephalin confirm";
            decision.x = obs.confirm_x;
            decision.y = obs.confirm_y;
            decision.wait_ms = 800;
            return decision;
        }

        // ---- step 1c: cancel (dialog is still open after the confirm) ---
        const bool confirm_seen = confirm_clicked_ ||
                                  obs.confirm_score >= obs.panel_threshold;
        if (confirm_seen && obs.cancel_score >= obs.cancel_threshold) {
            confirm_clicked_ = true;
            done_ = true;
            panel_idle_ticks_ = 0;
            decision.action = EnkephalinDecision::Action::Tap;
            decision.anchor = "enkephalin/enkephalin_cancel_assets";
            decision.message = "tap enkephalin cancel (flow complete)";
            decision.x = obs.cancel_x;
            decision.y = obs.cancel_y;
            decision.wait_ms = 800;
            return decision;
        }

        // "all in" is disabled/unmatched again: closing the dialog ends the run
        // instead of falling back to the lobby button (the tap loop bug).
        if (all_in_clicked_ && !confirm_seen &&
            obs.cancel_score >= obs.cancel_threshold) {
            done_ = true;
            panel_idle_ticks_ = 0;
            decision.action = EnkephalinDecision::Action::Tap;
            decision.anchor = "enkephalin/enkephalin_cancel_assets";
            decision.message = "enkephalin dialog closed; tap cancel";
            decision.x = obs.cancel_x;
            decision.y = obs.cancel_y;
            decision.wait_ms = 800;
            return decision;
        }

        // ---- stall watchdog: an unrecognised dialog must never soft-lock --
        // Three consecutive open-panel ticks with no ladder step matched. After
        // all-in the flow is finished, so finish; otherwise dismiss with cancel
        // (if visible at the lower cancel threshold) or a harmless blank-corner
        // tap that closes/advances the dialog without pressing a real control.
        // The counter resets on every real tap (below), so a dialog that *does*
        // respond to the dismiss tap gets its full three ticks again instead of
        // being killed mid-animation.
        if (++panel_idle_ticks_ >= 3) {
            panel_idle_ticks_ = 0;
            if (all_in_clicked_) {
                done_ = true;
                decision.action = EnkephalinDecision::Action::Done;
                decision.state = "DONE";
                decision.message = "enkephalin panel stalled after all-in; finishing";
                return decision;
            }
            // A stall while the panel is still open means this dialog is not the
            // one the ladder expects: dismiss it and let the run continue rather
            // than waiting for the batch stall timeout.
            done_ = true;
            decision.action = EnkephalinDecision::Action::Tap;
            decision.wait_ms = 500;
            if (obs.cancel_score >= obs.cancel_threshold) {
                decision.anchor = "enkephalin/enkephalin_cancel_assets";
                decision.message = "enkephalin panel stalled; tapping cancel";
                decision.x = obs.cancel_x;
                decision.y = obs.cancel_y;
            } else {
                decision.anchor = "blank_corner";
                decision.message =
                    "enkephalin panel stalled; tapping a blank corner to dismiss";
                decision.x = 10;
                decision.y = 10;
            }
            return decision;
        }

        decision.action = EnkephalinDecision::Action::Wait;
        decision.message = "enkephalin dialog is open; waiting for the next control";
        decision.wait_ms = 300;
        return decision;
    }

    // The dialog is closed: the ladder step is over either way, so a fresh
    // dialog on the next frame starts its idle budget from zero.
    panel_idle_ticks_ = 0;

    // ---- the dialog closed ------------------------------------------------
    if (confirm_clicked_) {
        done_ = true;
        decision.action = EnkephalinDecision::Action::Done;
        decision.state = "DONE";
        decision.message = "enkephalin confirm accepted (dialog closed)";
        return decision;
    }
    if (all_in_clicked_) {
        // We already touched the dialog and it went away: treat it as complete
        // rather than re-opening it (that is what produced the tap loop).
        done_ = true;
        decision.action = EnkephalinDecision::Action::Done;
        decision.state = "DONE";
        decision.message = "enkephalin dialog dismissed after all-in";
        return decision;
    }

    // ---- step 2: lobby module button --------------------------------------
    if (obs.boxVisible()) {
        decision.action = EnkephalinDecision::Action::Tap;
        decision.state = "LOBBY";
        decision.anchor = "home/enkephalin_box_assets";
        decision.message = "tap enkephalin module button";
        decision.x = obs.box_x;
        decision.y = obs.box_y;
        decision.wait_ms = 900;
        return decision;
    }

    decision.action = EnkephalinDecision::Action::Idle;
    decision.state = "LOBBY";
    decision.message = "nothing matched";
    return decision;
}

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

TaskConfig TaskConfig::fromJson(std::string_view json, std::string* error) {
    TaskConfig config;
    if (error != nullptr) error->clear();
    const std::string_view body = trimView(json);
    if (body.empty()) return config;

    std::string parse_error;
    const jsonlite::Value root = jsonlite::parse(body, &parse_error);
    if (!parse_error.empty() || !root.isObject()) {
        if (error != nullptr) {
            *error = "configJson: " +
                     (parse_error.empty() ? std::string("root must be an object")
                                          : parse_error);
        }
        return config;
    }

    auto intOr = [&root](const char* key, int fallback, int lo, int hi) {
        const jsonlite::Value* value = root.find(key);
        if (value == nullptr || !value->isNumber()) return fallback;
        const int parsed = static_cast<int>(value->asNumber(static_cast<double>(fallback)));
        if (parsed < lo) return lo;
        if (parsed > hi) return hi;
        return parsed;
    };
    auto boolOr = [&root](const char* key, bool fallback) {
        const jsonlite::Value* value = root.find(key);
        if (value == nullptr || !value->isBool()) return fallback;
        return value->asBool(fallback);
    };

    config.exp_count = intOr("set_EXP_count", config.exp_count, 0, 99);
    config.thread_count = intOr("set_thread_count", config.thread_count, 0, 99);
    config.daily_teams = intOr("daily_teams", config.daily_teams, 1, 40);
    config.use_continuous_combat =
        boolOr("use_continuous_combat", config.use_continuous_combat);
    // Upstream spells the count `use_continuous_combat_select` (combobox value);
    // the app's `continuous_combat_count` is the canonical key.
    config.continuous_combat_count = intOr(
        "continuous_combat_count", config.continuous_combat_count, 0, 99);
    if (root.find("continuous_combat_count") == nullptr) {
        config.continuous_combat_count = intOr(
            "use_continuous_combat_select", config.continuous_combat_count, 0, 99);
    }
    // Upstream `set_lunacy_to_enkephalin` is the same 0..3 combobox.
    config.lunacy_refresh_count =
        intOr("lunacy_refresh_count", config.lunacy_refresh_count, 0, 3);
    if (root.find("lunacy_refresh_count") == nullptr) {
        config.lunacy_refresh_count =
            intOr("set_lunacy_to_enkephalin", config.lunacy_refresh_count, 0, 3);
    }
    config.not_skip_whitegossypium =
        boolOr("not_skip_whitegossypium", config.not_skip_whitegossypium);
    config.select_team_by_order =
        boolOr("select_team_by_order", config.select_team_by_order);

    config.claim_mail_reward = boolOr("claim_mail_reward", config.claim_mail_reward);
    if (root.find("claim_mail_reward") == nullptr) {
        config.claim_mail_reward =
            boolOr("claim_mail_rewards", config.claim_mail_reward);
    }
    config.claim_mission_reward =
        boolOr("claim_mission_reward", config.claim_mission_reward);
    // Upstream `claim_mission_rewards` / `claim_battle_pass_rewards`.
    if (root.find("claim_mission_reward") == nullptr) {
        config.claim_mission_reward =
            boolOr("claim_mission_rewards", config.claim_mission_reward);
    }
    config.claim_pass_reward = boolOr("claim_pass_reward", config.claim_pass_reward);
    if (root.find("claim_pass_reward") == nullptr) {
        config.claim_pass_reward =
            boolOr("claim_battle_pass_rewards", config.claim_pass_reward);
    }

    config.mirror_count = intOr("set_mirror_count", config.mirror_count, 1, 99);
    config.hard_mirror = boolOr("hard_mirror", config.hard_mirror);
    config.floor_3_exit = boolOr("floor_3_exit", config.floor_3_exit);
    config.infinite_dungeons = boolOr("infinite_dungeons", config.infinite_dungeons);
    config.no_weekly_bonuses = boolOr("no_weekly_bonuses", config.no_weekly_bonuses);
    config.hard_mirror_single_bonuses =
        boolOr("hard_mirror_single_bonuses", config.hard_mirror_single_bonuses);
    config.save_rewards = boolOr("save_rewards", config.save_rewards);
    config.fight_to_last_man = boolOr("fight_to_last_man", config.fight_to_last_man);
    config.mirror_keyboard_navigation =
        boolOr("mirror_keyboard_navigation", config.mirror_keyboard_navigation);
    config.mirror_keyboard_simple_pathfinding = boolOr(
        "mirror_keyboard_simple_pathfinding", config.mirror_keyboard_simple_pathfinding);
    if (const jsonlite::Value* mode = root.find("floor_5_event_pack_mode");
        mode != nullptr && mode->isString()) {
        config.floor_5_event_pack_mode = std::string(mode->asString());
    }

    // Mirror Dungeon team presets: every enabled entry, in queue order.
    config.mirror_teams.clear();
    if (const jsonlite::Value* teams = root.find("teams_active_queue");
        teams != nullptr && teams->isArray() && teams->size() > 0) {
        std::vector<MirrorTeamConfig> parsed;
        parsed.reserve(teams->size());
        for (std::size_t i = 0; i < teams->size(); ++i) {
            const jsonlite::Value& team = teams->at(i);
            if (!team.isObject()) continue;
            MirrorTeamConfig entry = parseMirrorTeam(team);
            if (!entry.enabled) continue;
            parsed.push_back(std::move(entry));
        }
        if (parsed.empty()) {
            // Every preset was disabled: fall back to the first entry (or the
            // compiled defaults) so the pipeline still has a team to select.
            if (teams->at(0).isObject()) {
                MirrorTeamConfig first = parseMirrorTeam(teams->at(0));
                first.enabled = true;
                parsed.push_back(std::move(first));
            } else {
                parsed.emplace_back();
            }
        }
        config.mirror_teams = std::move(parsed);
    }

    // The first active preset also drives the single-value toggles the daily
    // pipelines share (kept for backwards compatibility with older callers).
    if (!config.mirror_teams.empty()) {
        const MirrorTeamConfig& first = config.mirror_teams.front();
        config.shop_heal = first.shop_heal;
        config.shop_buy = first.shop_buy;
        config.observe_ego_gift = first.observe_ego_gift;
    }

    config.dry_run = boolOr("dry_run", config.dry_run);
    if (const jsonlite::Value* pkg = root.find("game_package");
        pkg != nullptr && pkg->isString() && !pkg->asString().empty()) {
        config.game_package = std::string(pkg->asString());
    }
    config.screenshot_interval_ms =
        intOr("screenshot_interval", config.screenshot_interval_ms, 100, 5000);
    config.tap_cooldown_ms =
        intOr("tap_cooldown_ms", config.tap_cooldown_ms, 0, 5000);
    // The app stores the watchdog in seconds.
    if (const jsonlite::Value* stall = root.find("task_stall_timeout");
        stall != nullptr && stall->isNumber()) {
        config.stall_timeout_sec = static_cast<int>(stall->asNumber(180.0));
        if (config.stall_timeout_sec < 10) config.stall_timeout_sec = 10;
        if (config.stall_timeout_sec > 3600) config.stall_timeout_sec = 3600;
    } else {
        config.stall_timeout_sec = intOr("stall_timeout_sec", config.stall_timeout_sec,
                                         10, 3600);
    }
    config.release_node_detector =
        boolOr("release_node_detector", config.release_node_detector);
    config.theme_pack_fallback_drag =
        boolOr("theme_pack_fallback_drag", config.theme_pack_fallback_drag);
    // The app's `preferred_thresholds` slider (`AalcConfig.preferredThresholds`,
    // range -2..5). Negative weights are meaningful (the pack list uses -5 for
    // "unknown"), so the clamp is -10..10 rather than the slider range.
    config.preferred_thresholds =
        intOr("preferred_thresholds", config.preferred_thresholds,
              kPreferredThresholdsUnset, 10);

    // Theme pack weights arrive as an object; keep them ordered by weight
    // (highest first) because that is the selection order the mirror task uses.
    if (const jsonlite::Value* weights = root.find("theme_pack_weights");
        weights != nullptr && weights->isObject()) {
        std::vector<std::pair<int, std::string>> ordered;
        ordered.reserve(weights->size());
        for (std::size_t i = 0; i < weights->size(); ++i) {
            const std::string key(weights->keyAt(i));
            if (key.empty()) continue;
            ordered.emplace_back(
                static_cast<int>(weights->at(i).asNumber(0.0)), key);
        }
        std::stable_sort(ordered.begin(), ordered.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        config.theme_pack_weights.clear();
        for (const auto& entry : ordered) {
            if (entry.first <= 0) continue;
            config.theme_pack_weights.push_back(entry.second);
        }
    }

    return config;
}

// ---------------------------------------------------------------------------
// Task ids / queue
// ---------------------------------------------------------------------------

std::string_view MirrorTeamConfig::archetypeName(int archetype) noexcept {
    // Same order as the app's `AalcCatalog.ARCHETYPES`.
    static constexpr std::string_view kNames[10] = {
        "burn", "bleed", "tremor", "rupture", "poise",
        "sinking", "charge", "slash", "pierce", "blunt"};
    if (archetype < 0 || archetype >= 10) return kNames[0];
    return kNames[archetype];
}

const std::vector<int>& MirrorTeamConfig::giftOrder() const noexcept {
    // The app sends the priority array itself (`startingGiftOrder`, 1..3 per
    // eligible row); a deselected row simply drops out, so a 1- or 2-entry list
    // is honoured as-is. Only an *empty* vector (config built in code) falls
    // back to the compiled `{1, 2, 3}`.
    static const std::vector<int> kDefault = {1, 2, 3};
    return opening_items_order_list.empty() ? kDefault : opening_items_order_list;
}

const MirrorTeamConfig& TaskConfig::mirrorTeamFor(int completed) const {
    if (mirror_teams.empty()) {
        static const MirrorTeamConfig kDefault;
        return kDefault;
    }
    const std::size_t size = mirror_teams.size();
    const std::size_t index =
        size == 0 ? 0 : static_cast<std::size_t>(completed < 0 ? 0 : completed) % size;
    return mirror_teams[index];
}

bool isKnownTaskId(std::string_view task_id) {
    return task_id == "daily_enkephalin" || task_id == "daily_enkephalin_dry" ||
           task_id == "daily_enkephalin_live" || task_id == "daily_exp" ||
           task_id == "daily_thread" || task_id == "daily_rewards" ||
           task_id == "mirror_dungeon" || task_id == "observe" ||
           task_id == "auto";
}

std::vector<std::string> parseTaskQueue(std::string_view task_id) {
    std::vector<std::string> out;
    std::string_view body = trimView(task_id);
    if (body.empty()) return out;

    const std::string_view batch_prefix = "batch:";
    if (body.size() >= batch_prefix.size() &&
        body.substr(0, batch_prefix.size()) == batch_prefix) {
        body.remove_prefix(batch_prefix.size());
    }

    while (!body.empty()) {
        const std::size_t comma = body.find(',');
        const std::string_view item =
            trimView(comma == std::string_view::npos ? body : body.substr(0, comma));
        if (!item.empty()) out.emplace_back(item);
        if (comma == std::string_view::npos) break;
        body.remove_prefix(comma + 1);
    }
    return out;
}

std::string taskStatusJson(std::string_view task_id, std::string_view state,
                           int batch_index, int batch_size,
                           std::string_view message) {
    std::string json = "{";
    json += jsonlite::member("task", jsonlite::quote(task_id)) + ",";
    json += jsonlite::member("state", jsonlite::quote(state)) + ",";
    json += jsonlite::member("batch_index", std::to_string(batch_index)) + ",";
    json += jsonlite::member("batch_size", std::to_string(batch_size)) + ",";
    json += jsonlite::member("message", jsonlite::quote(message));
    json += "}";
    return json;
}

}  // namespace aalc
