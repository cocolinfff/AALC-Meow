// AALC-Android — Mirror Dungeon shop finite-state machine + `assets/rules.json`.
//
// This is a clean, per-tick, non-blocking port of upstream AALC's
// `tasks/mirror/in_shop.py` shop phase. One `step()` call consumes one captured
// frame and answers with *exactly one* input decision (tap / swipe / wait), so a
// task loop can drive the shop without ever blocking the capture thread and
// without the heal -> return -> heal tap loop the live phone exposed.
//
// Sub-state order (upstream `Shop.in_shop`):
//
//   SkillReplace -> Heal -> Sell -> Buy -> Fuse -> Enhance -> Leave
//
// Each stage latches its own "done" flag for the current shop visit, so a
// glitching frame can never restart a completed stage. `resetVisit()` clears
// every latch; the controller also calls it automatically as soon as no shop
// panel is on screen any more.
//
// The rules list (`must_purchase`, `must_be_abandoned`, `fusion_result`) comes
// from `<resourceDir>/assets/rules.json`, the same file the app ships.
//
// The class is deliberately frame-only: it never touches IDeviceBridge. The
// caller (Wave 2B's TaskRunner wiring) executes the returned action.

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "aalc/aalc_task_runner.hpp"

namespace aalc {

/// The shop's rule lists, loaded from `assets/rules.json`.
struct ShopRules {
    std::vector<std::string> must_purchase;
    std::vector<std::string> must_be_abandoned;
    std::vector<std::string> fusion_result;
    bool loaded_from_file = false;

    /// Reads `<resource_dir>/assets/rules.json`. A missing or malformed file
    /// yields empty lists (safe defaults) with `loaded_from_file == false`;
    /// every list keeps the on-disk order.
    [[nodiscard]] static ShopRules loadFromDir(const std::string& resource_dir);
};

/// Extracts the shop money value from an `OcrEngine::runOcr` JSON document.
///
/// Port of upstream `in_shop.py::_get_cost` digit normalisation: exact digits
/// win first, then the common OCR substitutions are applied
/// (`O/o/D/Q -> 0`, `I/l/|/! -> 1`, `Z/z -> 2`, `S/s -> 5`, `G -> 6`,
/// `B -> 8`, `h -> 4`), non-digits are stripped and the leading run parsed.
/// Returns -1 when no line is readable.
[[nodiscard]] int parseShopCostFromOcr(std::string_view ocr_json);

/// OCR seam for the host tests (and for a future frame replay). The controller
/// asks this for the same JSON `OcrEngine::runOcr` would return for a bbox
/// anchor id such as `mirror/shop/my_money_bbox`.
class ShopOcrSource {
public:
    virtual ~ShopOcrSource() = default;
    [[nodiscard]] virtual std::string ocrJson(std::string_view bbox_anchor_id) const = 0;
};

/// One per-tick shop decision.
struct ShopAction {
    bool handled = false;
    std::string state;  ///< e.g. "MIRROR_SHOP_HEAL", "MIRROR_SHOP_BUY"
    std::string action; ///< "tap" | "swipe" | "wait"
    std::string anchor; ///< manifest id that drove the decision
    int x = 0;
    int y = 0;
    int x2 = 0; ///< swipe destination
    int y2 = 0;
    int swipe_duration_ms = 0;
    int wait_ms = 700;
    std::string message;
};

/**
 * Per-tick Mirror Dungeon shop controller.
 *
 * `step()` is a pure decision: it never injects input. One decision is produced
 * per call, and `handled == false` means "this frame is not a shop screen".
 */
class MirrorShopController {
public:
    MirrorShopController();
    ~MirrorShopController();

    MirrorShopController(const MirrorShopController&) = delete;
    MirrorShopController& operator=(const MirrorShopController&) = delete;

    /// Clears every per-visit latch (stage cursor, heal/sell/buy/fuse/enhance
    /// flags, refresh budgets, selected-gift caches). Call on shop entry.
    void resetVisit();

    /// Replaces the rule lists from `<resource_dir>/assets/rules.json`.
    void loadRules(const std::string& resource_dir);

    [[nodiscard]] const ShopRules& rules() const noexcept;

    /// Installs the deterministic OCR seam used by the host tests.
    void setOcrSource(const ShopOcrSource* source) noexcept;

    /**
     * Evaluates one frame on the Mirror Dungeon shop screen (or an open shop
     * sub-panel like heal / sell / fuse / enhance / skill-replace).
     *
     * @return `handled=true` and the exact action to execute, or
     *         `handled=false` when no shop page is visible (the visit is reset).
     */
    ShopAction step(const FrameView& frame, const MirrorTeamConfig& team, int floor,
                    AnchorEngine& anchors, const TaskAnchorSource* override_source,
                    OcrEngine* ocr);

    /// True once a shop page has been observed this visit.
    [[nodiscard]] bool visitActive() const noexcept;

    /// Current stage, e.g. "MIRROR_SHOP_HEAL" (diagnostics/tests).
    [[nodiscard]] std::string stageName() const;

    /// Last readable shop Cost, or -1 when the money plate could not be read.
    /// Refreshed by every Buy-stage cost gate (`readShopCost()`), so the task
    /// runner can log the wallet alongside the FSM decision.
    [[nodiscard]] int lastShopCost() const noexcept;

    /**
     * True when a shop modal is on screen: `refresh_keyword_confirm_assets`,
     * or `power_up_assets` / `fuse_to_select_keyword_assets` /
     * `fuse_gift_confirm_assets` / `fuse_ego_gift_assets` /
     * `skill_replacement_confirm_assets`.
     *
     * `step()` only consults this for an *already latched* visit, so a modal
     * covering `shop_coins_assets` never wipes the visit while it can never
     * start one from battle/loading art. The full-frame
     * `keyword_<archetype>` and 16x9 `sort_button` crops are deliberately not
     * probed: they false-matched battle screens and latched bogus shop visits
     * (live 12-14 23:39-23:46).
     *
     * Evaluates `frame` with the given seam (does not consume `step()` state).
     */
    [[nodiscard]] bool dialogVisible(const FrameView& frame,
                                     const MirrorTeamConfig& team,
                                     AnchorEngine& anchors,
                                     const TaskAnchorSource* override_source) const;

    /// Same predicate against the most recent `step()` frame binding. Returns
    /// false before the first `step()` call.
    [[nodiscard]] bool dialogVisible() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace aalc
