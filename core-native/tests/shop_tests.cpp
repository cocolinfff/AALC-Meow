// AALC-Android — standalone host tests for the Mirror Dungeon shop FSM.
//
// Separate CTest executable (registered in Wave 2B), so this file carries its own
// `main()` and never collides with `unit_tests.cpp`. Drives
// `MirrorShopController` through the same `TaskAnchorSource` seam the task
// runner uses, plus the `ShopOcrSource` seam for the money OCR.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "aalc/aalc_anchor_engine.hpp"
#include "aalc/mirror_shop.hpp"
#include "aalc/task_flow.hpp"

namespace {

using aalc::AnchorEngine;
using aalc::AnchorMatch;
using aalc::FrameView;
using aalc::MirrorShopController;
using aalc::MirrorTeamConfig;
using aalc::ShopAction;
using aalc::ShopOcrSource;
using aalc::TaskAnchorSource;

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "  FAIL %s:%d  %s\n", __FILE__, __LINE__,   \
                         #cond);                                             \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!((a) == (b))) {                                                 \
            std::fprintf(stderr, "  FAIL %s:%d  %s == %s\n", __FILE__,       \
                         __LINE__, #a, #b);                                  \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_STR(a, b)                                                      \
    do {                                                                     \
        ++g_checks;                                                          \
        if ((a) != (b)) {                                                    \
            std::fprintf(stderr, "  FAIL %s:%d  \"%s\" != \"%s\"\n", __FILE__, \
                         __LINE__, std::string(a).c_str(),                    \
                         std::string(b).c_str());                            \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

/// Scripted anchor source: an id matches only while the current "screen" lists
/// it, exactly like the task runner's unit-test seam.
class ScriptedAnchors final : public TaskAnchorSource {
public:
    struct Spot {
        int x;
        int y;
        float score;
    };
    using Screen = std::map<std::string, Spot>;
    using Multi = std::map<std::string, std::vector<Spot>>;

    void setScreen(Screen screen) { screen_ = std::move(screen); }
    void setMulti(Multi multi) { multi_ = std::move(multi); }

    [[nodiscard]] AnchorMatch match(const std::string& id) const override {
        AnchorMatch result;
        const auto it = screen_.find(id);
        if (it == screen_.end()) {
            result.error = "not on this screen";
            return result;
        }
        result.score = it->second.score;
        result.matched = true;
        result.match_x = it->second.x;
        result.match_y = it->second.y;
        result.tap_x = it->second.x;
        result.tap_y = it->second.y;
        return result;
    }

    [[nodiscard]] std::vector<AnchorMatch> matchAll(
        const std::string& id) const override {
        std::vector<AnchorMatch> hits;
        const auto it = multi_.find(id);
        if (it == multi_.end()) return hits;
        for (const Spot& spot : it->second) {
            AnchorMatch hit;
            hit.score = spot.score;
            hit.matched = true;
            hit.match_x = spot.x;
            hit.match_y = spot.y;
            hit.tap_x = spot.x;
            hit.tap_y = spot.y;
            hits.push_back(hit);
        }
        return hits;
    }

private:
    Screen screen_;
    Multi multi_;
};

/// Scripted money OCR: what `runOcr` would answer for each bbox id.
class ScriptedOcr final : public ShopOcrSource {
public:
    mutable std::map<std::string, std::string> values;

    [[nodiscard]] std::string ocrJson(std::string_view id) const override {
        const auto it = values.find(std::string(id));
        return it == values.end() ? std::string() : it->second;
    }

    static std::string money(int value) {
        return "{\"ok\":true,\"lines\":[{\"text\":\"" + std::to_string(value) +
               "\",\"score\":0.98,\"box\":[0,0,1,1]}]}";
    }
};

const FrameView& flatFrame() {
    static std::vector<uint8_t> rgba;
    static FrameView frame;
    if (rgba.empty()) {
        rgba.assign(static_cast<std::size_t>(1280) * 720 * 4, 96);
        frame.rgba_data = rgba.data();
        frame.width = 1280;
        frame.height = 720;
        frame.stride = 1280 * 4;
        frame.timestamp_ms = 1;
    }
    return frame;
}

constexpr const char* kShopCoins = "mirror/shop/shop_coins_assets";
constexpr const char* kHealAll = "mirror/shop/heal_sinner/heal_all_sinner_assets";
constexpr const char* kHealReturn =
    "mirror/shop/heal_sinner/heal_sinner_return_assets";
constexpr const char* kBuyMust = "mirror/shop/must_purchase/carmilla";
constexpr const char* kPurchase = "mirror/shop/purchase_assets";
constexpr const char* kEgoConfirm = "mirror/road_in_mir/ego_gift_get_confirm_assets";
constexpr const char* kLeave = "mirror/shop/leave_assets";
constexpr const char* kLeaveConfirm = "mirror/shop/leave_shop_confirm_assets";
constexpr const char* kReturn = "mirror/shop/return_assets";
constexpr const char* kFuseGift = "mirror/shop/fuse_gift_assets";
constexpr const char* kFuseToSelect = "mirror/shop/fuse_to_select_keyword_assets";
constexpr const char* kFuseConfirm = "mirror/shop/fuse_gift_confirm_assets";
constexpr const char* kFuseNinety = "mirror/shop/fuse_90%_assets";
constexpr const char* kFuseEgoGift = "mirror/shop/fuse_ego_gift_assets";
constexpr const char* kFuseLabel = "mirror/shop/fuse_label";
constexpr const char* kGiftsListBlock = "mirror/shop/gifts_list_block";
/// In-panel (Fusion / Enhance) archetype gift icon: 20x21, not the 14x18
/// `shop_<archetype>` shelf badge.
constexpr const char* kEnhanceGiftBleed = "mirror/shop/enhance_gifts/bleed";
/// 20x21 in-panel discardable archetype icon that cross-matched Burn gifts on
/// the live phone (12-14 22:25:14-24).
constexpr const char* kEnhancePierce = "mirror/shop/enhance_gifts/pierce";
constexpr const char* kShopBurn = "mirror/shop/enhance_gifts/shop_burn";
/// Post-fuse preview dialog ✓ — upstream `enhance_and_fuse_and_sell_confirm_assets`
/// (`in_shop.py:653-656`, `770-773`). Deliberately a *different* anchor from the
/// keyword picker's `fuse_gift_confirm_assets`.
constexpr const char* kPostFuseConfirm =
    "mirror/shop/enhance_and_fuse_and_sell_confirm_assets";

std::string buildAssetsDir() {
    if (const char* env = std::getenv("AALC_BUILD_ASSETS_DIR")) {
        if (*env != '\0') return std::string(env);
    }
    namespace fs = std::filesystem;
    const char* candidates[] = {
        "build-assets",
        "../build-assets",
        "../../build-assets",
        "../../../build-assets",
    };
    for (const char* c : candidates) {
        std::error_code ec;
        if (fs::exists(fs::path(c) / "assets" / "rules.json", ec)) {
            return fs::weakly_canonical(fs::path(c), ec).string();
        }
    }
    return "build-assets";
}

// ---------------------------------------------------------------------------
// rules.json loader against the real build-assets tree
// ---------------------------------------------------------------------------

void testRulesLoading() {
    const std::string dir = buildAssetsDir();
    const aalc::ShopRules rules = aalc::ShopRules::loadFromDir(dir);
    CHECK(rules.loaded_from_file);
    CHECK_EQ(rules.must_purchase.size(), std::size_t{5});
    CHECK_EQ(rules.must_be_abandoned.size(), std::size_t{19});
    CHECK_EQ(rules.fusion_result.size(), std::size_t{31});
    if (!rules.must_purchase.empty()) {
        CHECK_STR(rules.must_purchase.front(), "mirror/shop/must_purchase/carmilla");
        CHECK_STR(rules.must_purchase.back(),
                  "mirror/shop/must_purchase/piece_of_relationship");
    }
    if (rules.must_be_abandoned.size() >= 2) {
        CHECK_STR(rules.must_be_abandoned[0],
                  "mirror/shop/must_be_abandoned/leave0_fragment1");
        CHECK_STR(rules.must_be_abandoned[1],
                  "mirror/shop/must_be_abandoned/leave0_fragment2");
    }
    if (!rules.fusion_result.empty()) {
        CHECK_STR(rules.fusion_result.front(), "mirror/shop/fusion_result/bleed_1");
    }

    // Missing directory keeps the safe empty defaults.
    const aalc::ShopRules missing =
        aalc::ShopRules::loadFromDir("C:/definitely/not/a/real/dir");
    CHECK(!missing.loaded_from_file);
    CHECK(missing.must_purchase.empty());
    CHECK(missing.must_be_abandoned.empty());
    CHECK(missing.fusion_result.empty());
}

// ---------------------------------------------------------------------------
// parseShopCostFromOcr
// ---------------------------------------------------------------------------

void testParseShopCost() {
    using aalc::parseShopCostFromOcr;

    auto lines = [](const std::string& text) {
        return "{\"ok\":true,\"lines\":[{\"text\":\"" + text +
               "\",\"score\":0.95,\"box\":[0,0,10,10]}]}";
    };

    CHECK_EQ(parseShopCostFromOcr(lines("305")), 305);
    CHECK_EQ(parseShopCostFromOcr(lines("3O5")), 305);   // O -> 0
    CHECK_EQ(parseShopCostFromOcr(lines("l20")), 120);   // l -> 1
    CHECK_EQ(parseShopCostFromOcr(lines("I23")), 123);   // I -> 1
    CHECK_EQ(parseShopCostFromOcr(lines("ZS")), 25);     // Z->2, S->5
    CHECK_EQ(parseShopCostFromOcr(lines("G0")), 60);     // G -> 6
    CHECK_EQ(parseShopCostFromOcr(lines("B8")), 88);     // B -> 8
    CHECK_EQ(parseShopCostFromOcr(lines("1,234")), 1234);  // comma stripped
    CHECK_EQ(parseShopCostFromOcr(lines("  42 ")), 42);

    // Empty / non-shop / no lines -> -1.
    CHECK_EQ(parseShopCostFromOcr(""), -1);
    CHECK_EQ(parseShopCostFromOcr("{}"), -1);
    CHECK_EQ(parseShopCostFromOcr("{\"lines\":[]}"), -1);
    CHECK_EQ(parseShopCostFromOcr("not json"), -1);
    CHECK_EQ(parseShopCostFromOcr("{\"lines\":[{\"text\":\"gift\"}]}"), -1);
    // A single remappable letter is not enough to turn a word into a cost.
    CHECK_EQ(parseShopCostFromOcr("{\"lines\":[{\"text\":\"gift305\"}]}"), -1);

    // A second line that reads cleanly wins if the first is garbage.
    const std::string two =
        "{\"lines\":[{\"text\":\"gift\"},{\"text\":\"275\"}]}";
    CHECK_EQ(parseShopCostFromOcr(two), 275);
}

// ---------------------------------------------------------------------------
// Page detection
// ---------------------------------------------------------------------------

void testNotInShop() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;

    script.setScreen({{"home/window_assets", {640, 360, 0.95f}}});
    const ShopAction action = controller.step(flatFrame(), MirrorTeamConfig{}, 1,
                                              engine, &script, nullptr);
    CHECK(!action.handled);
    CHECK_STR(action.action, "wait");
    CHECK(!controller.visitActive());
}

void testPanelAnchorActivates() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;

    // A sub-panel alone (no shop_coins) still counts as "in shop".
    script.setScreen({{kHealReturn, {1132, 647, 0.95f}}});
    MirrorTeamConfig team;
    team.shop_heal = false;
    team.shop_buy = false;
    team.shop_fuse = false;
    team.shop_sell = false;
    team.shop_enhance = false;
    const ShopAction action = controller.step(flatFrame(), team, 1, engine,
                                              &script, nullptr);
    CHECK(action.handled);
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
}

// ---------------------------------------------------------------------------
// ignore_shop[floor-1]
// ---------------------------------------------------------------------------

void testIgnoreShopGoesStraightToLeave() {
    const int floors[5] = {1, 2, 4, 5, 3};
    for (int index = 0; index < 5; ++index) {
        const int floor = floors[index];
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;

        // Everything is visible; the ignore flag alone must force Leave.
        script.setScreen({
            {kShopCoins, {551, 137, 0.95f}},
            {kHealAll, {1151, 346, 0.95f}},
            {kPurchase, {753, 484, 0.95f}},
            {kLeave, {1132, 647, 0.95f}},
        });
        MirrorTeamConfig team;
        team.skill_replace_enabled = true;
        team.shop_heal = true;
        team.shop_buy = true;
        team.shop_fuse = true;
        team.shop_sell = true;
        team.shop_enhance = true;
        team.ignore_shop[static_cast<std::size_t>(floor - 1)] = true;

        const ShopAction action = controller.step(flatFrame(), team, floor, engine,
                                                  &script, nullptr);
        CHECK(action.handled);
        CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
        CHECK_STR(action.anchor, kLeave);

        // A different floor is NOT ignored: the heal stage runs first.
        controller.resetVisit();
        MirrorTeamConfig other = team;
        other.ignore_shop = {false, false, false, false, false};
        const ShopAction not_ignored =
            controller.step(flatFrame(), other, floor, engine, &script, nullptr);
        CHECK_STR(not_ignored.state, "MIRROR_SHOP_HEAL");
    }
}

// ---------------------------------------------------------------------------
// Heal: <100 cost gate and the single-visit latch
// ---------------------------------------------------------------------------

void testHealSingleVisitLatch() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;
    ScriptedOcr ocr;

    MirrorTeamConfig team;
    team.shop_heal = true;
    team.shop_buy = false;
    team.shop_fuse = false;
    team.shop_sell = false;
    team.shop_enhance = false;

    controller.setOcrSource(&ocr);
    ocr.values["mirror/shop/my_money_heal_bbox"] = ScriptedOcr::money(500);

    // Frame 1: shop + heal entry -> open the heal panel.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/heal_sinner/heal_sinner_assets",
                       {169, 473, 0.95f}}});
    ShopAction action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK(action.handled);
    CHECK_STR(action.state, "MIRROR_SHOP_HEAL");

    // Frame 2: heal-all visible -> tapped exactly once.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kHealAll, {1151, 346, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kHealAll);

    // Frame 3: return button -> back to the shop, latch heal_done.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kHealReturn, {1132, 647, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kHealReturn);

    // Frame 4: if heal-all is still on screen it must NOT be tapped again.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kHealAll, {1151, 346, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK(action.anchor != kHealAll);
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");

    // A brand-new visit (page gone, then back) heals again.
    controller.step(flatFrame(), team, 1, engine, nullptr, nullptr);  // not in shop

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kHealAll, {1151, 346, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kHealAll);
}

void testHealCostGate() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;
    ScriptedOcr ocr;

    MirrorTeamConfig team;
    team.shop_heal = true;
    team.shop_buy = false;
    team.shop_fuse = false;
    team.shop_sell = false;
    team.shop_enhance = false;

    controller.setOcrSource(&ocr);

    // 60 < 100 -> skip heal entirely; the next stage is Leave.
    ocr.values["mirror/shop/my_money_heal_bbox"] = ScriptedOcr::money(60);
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kHealAll, {1151, 346, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    const ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    CHECK_STR(action.anchor, kLeave);

    // Unreadable OCR -> the heal still happens (upstream `cost < 0`).
    controller.resetVisit();
    ocr.values.clear();
    const ShopAction fallback =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(fallback.anchor, kHealAll);
}

// ---------------------------------------------------------------------------
// Buy: must_purchase first, then refresh budgets
// ---------------------------------------------------------------------------

void testBuyMustPurchaseAndRefresh() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;
    ScriptedOcr ocr;

    controller.loadRules(buildAssetsDir());

    MirrorTeamConfig team;
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_fuse = false;
    team.shop_enhance = false;
    team.shop_buy = true;
    team.shop_strategy = 0;
    team.max_keyword_refresh = 1;
    team.max_normal_refresh = 1;

    controller.setOcrSource(&ocr);
    ocr.values["mirror/shop/my_money_bbox"] = ScriptedOcr::money(400);

    const std::map<std::string, ScriptedAnchors::Spot> shelf = {
        {kShopCoins, {551, 137, 0.95f}},
        {kBuyMust, {400, 300, 0.90f}},
        {"mirror/shop/refresh_keyword_assets", {1100, 121, 0.95f}},
        {"mirror/shop/refresh_assets", {956, 121, 0.95f}},
    };
    script.setScreen(shelf);

    ShopAction action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_BUY");
    CHECK_STR(action.anchor, kBuyMust);

    // Pending buy: the purchase button is tapped, then the gift confirm.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPurchase, {753, 484, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kPurchase);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kEgoConfirm, {602, 531, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kEgoConfirm);

    // Shelf exhausted (the must-purchase crop is still there, but the same
    // item was already bought): a keyword refresh fires because cost >= 300.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kBuyMust, {400, 300, 0.90f}},
                      {"mirror/shop/refresh_keyword_assets", {1100, 121, 0.95f}},
                      {"mirror/shop/refresh_assets", {956, 121, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/refresh_keyword_assets");

    // The dialog then selects the active archetype's keyword (`burn`, 0). It
    // deliberately has no `shop_coins_assets`: `dialogVisible()` must keep the
    // visit alive instead of `resetAll()`.
    script.setScreen({
        {"mirror/shop/refresh_keyword_confirm_assets", {747, 560, 0.95f}},
        {"mirror/shop/keyword/keyword_burn", {747, 300, 0.95f}},
    });
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK(action.handled);
    CHECK_STR(action.state, "MIRROR_SHOP_BUY");
    CHECK_STR(action.anchor, "mirror/shop/keyword/keyword_burn");

    // Confirm the dialog.
    script.setScreen(
        {{"mirror/shop/refresh_keyword_confirm_assets", {747, 560, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/refresh_keyword_confirm_assets");

    // The confirm disappeared: Verify counts the refresh and only then is the
    // budget spent (this tick is a settle wait, not a shelf tap).
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kBuyMust, {400, 300, 0.90f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.action, "wait");
    CHECK_STR(action.state, "MIRROR_SHOP_BUY");

    // Then the normal refresh (keyword budget now spent, cost 400 >= 200).
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kBuyMust, {400, 300, 0.90f}},
                      {"mirror/shop/refresh_keyword_assets", {1100, 121, 0.95f}},
                      {"mirror/shop/refresh_assets", {956, 121, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/refresh_assets");

    // The refresh brought a new instance of the must-purchase gift in: buy it.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kBuyMust, {600, 300, 0.90f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kBuyMust);

    // Complete that purchase, then clear the shelf: budgets are exhausted, so
    // Buy finishes and Leave takes over.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPurchase, {753, 484, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kPurchase);
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kEgoConfirm, {602, 531, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kEgoConfirm);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/refresh_assets", {956, 121, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
}

void testBuyRefreshSkippedWhenPoor() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;
    ScriptedOcr ocr;

    MirrorTeamConfig team;
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_fuse = false;
    team.shop_enhance = false;
    team.shop_buy = true;
    team.max_keyword_refresh = 3;
    team.max_normal_refresh = 3;

    controller.setOcrSource(&ocr);
    ocr.values["mirror/shop/my_money_bbox"] = ScriptedOcr::money(150);  // < 200

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/refresh_keyword_assets", {1100, 121, 0.95f}},
                      {"mirror/shop/refresh_assets", {956, 121, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    const ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
}

/// Live bug: `stepBuy` tapped shelf gift after shelf gift although none were
/// affordable (no `purchase_assets` ever appeared, the "Insufficient Cost"
/// popup was dismissed by the ego-confirm ✓, then another tile was tried).
///
/// A readable Cost below the gift floor must end buying immediately, and a
/// shelf tile whose tap never opens the purchase dialog must be remembered so
/// it is never re-tapped; two such failures end the shelf walk.
void testBuySkipsUnaffordableGiftsAndDoesNotLoop() {
    // ---- (a) cost 120 < 150: no shelf tap at all, no paid refresh.
    {
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;
        ScriptedOcr ocr;

        MirrorTeamConfig team;
        team.shop_heal = false;
        team.shop_sell = false;
        team.shop_fuse = false;
        team.shop_enhance = false;
        team.shop_buy = true;
        team.max_keyword_refresh = 3;
        team.max_normal_refresh = 3;

        controller.setOcrSource(&ocr);
        ocr.values["mirror/shop/my_money_bbox"] = ScriptedOcr::money(120);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kBuyMust, {400, 300, 0.90f}},
                          {"mirror/shop/refresh_keyword_assets", {1100, 121, 0.95f}},
                          {"mirror/shop/refresh_assets", {956, 121, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});

        ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.action, "wait");
        CHECK(action.anchor != kBuyMust);
        CHECK_EQ(controller.lastShopCost(), 120);

        // The next tick advances to Leave: no buy, no refresh.
        bool reached_leave = false;
        for (int tick = 0; tick < 4; ++tick) {
            action = controller.step(flatFrame(), team, 1, engine, &script,
                                     nullptr);
            CHECK(action.anchor != kBuyMust);
            CHECK(action.anchor != "mirror/shop/refresh_assets");
            CHECK(action.anchor != "mirror/shop/refresh_keyword_assets");
            if (action.state == "MIRROR_SHOP_LEAVE") {
                CHECK_STR(action.anchor, kLeave);
                reached_leave = true;
                break;
            }
        }
        CHECK(reached_leave);
    }

    // ---- (b) cost 160 (>= floor, < refresh): two failed shelf taps, each
    // tile tried once, then Buy latches and Leave takes over.
    {
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;
        ScriptedOcr ocr;

        MirrorTeamConfig team;
        team.archetype = 0;  // burn (kShopBurn)
        team.shop_heal = false;
        team.shop_sell = false;
        team.shop_fuse = false;
        team.shop_enhance = false;
        team.shop_buy = true;
        team.max_keyword_refresh = 3;
        team.max_normal_refresh = 3;

        controller.setOcrSource(&ocr);
        ocr.values["mirror/shop/my_money_bbox"] = ScriptedOcr::money(160);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {"mirror/shop/refresh_keyword_assets", {1100, 121, 0.95f}},
                          {"mirror/shop/refresh_assets", {956, 121, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});
        // Two burn shelf badges at distinct tiles. No `purchase_assets` is
        // ever scripted, i.e. both buys fail exactly like an unaffordable one.
        script.setMulti({{kShopBurn,
                          {{799, 287, 0.95f}, {646, 440, 0.95f}}}});

        std::vector<std::pair<int, int>> gift_taps;
        bool reached_leave = false;
        for (int tick = 0; tick < 40; ++tick) {
            const ShopAction action =
                controller.step(flatFrame(), team, 1, engine, &script,
                                nullptr);
            if (action.anchor == kShopBurn) {
                CHECK_STR(action.action, "tap");
                gift_taps.emplace_back(action.x, action.y);
            }
            CHECK(action.anchor != "mirror/shop/refresh_assets");
            CHECK(action.anchor != "mirror/shop/refresh_keyword_assets");
            if (action.state == "MIRROR_SHOP_LEAVE") {
                CHECK_STR(action.anchor, kLeave);
                reached_leave = true;
                break;
            }
        }

        CHECK(reached_leave);
        CHECK_EQ(controller.lastShopCost(), 160);
        // Exactly two attempts on two distinct tiles: neither is re-tapped.
        CHECK_EQ(gift_taps.size(), std::size_t{2});
        if (gift_taps.size() == 2) {
            CHECK(gift_taps[0] != gift_taps[1]);
        }
    }
}

// ---------------------------------------------------------------------------
// Keyword refresh dialog: refresh -> keyword_<archetype> -> confirm -> verify
// ---------------------------------------------------------------------------

void testKeywordRefreshSelectsArchetypeAndVerifies() {
    constexpr const char* kRefreshKeyword = "mirror/shop/refresh_keyword_assets";
    constexpr const char* kRefreshKeywordConfirm =
        "mirror/shop/refresh_keyword_confirm_assets";
    constexpr const char* kKeywordBurn = "mirror/shop/keyword/keyword_burn";

    auto makeTeam = [] {
        MirrorTeamConfig team;
        team.archetype = 0;  // burn
        team.shop_heal = false;
        team.shop_sell = false;
        team.shop_buy = true;
        team.shop_fuse = false;
        team.shop_enhance = false;
        team.max_keyword_refresh = 1;
        team.max_normal_refresh = 1;
        return team;
    };

    // ---- success: keyword -> confirm -> verify spends exactly one refresh.
    {
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;
        ScriptedOcr ocr;
        const MirrorTeamConfig team = makeTeam();

        controller.setOcrSource(&ocr);
        ocr.values["mirror/shop/my_money_bbox"] = ScriptedOcr::money(400);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kRefreshKeyword, {1100, 121, 0.95f}},
                          {"mirror/shop/refresh_assets", {956, 121, 0.95f}}});
        ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.anchor, kRefreshKeyword);
        CHECK(!controller.dialogVisible());

        // Dialog-only frame (no shop coins): the archetype label is tapped.
        script.setScreen({{kRefreshKeywordConfirm, {747, 560, 0.95f}},
                          {kKeywordBurn, {747, 300, 0.95f}}});
        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK(action.handled);
        CHECK_STR(action.state, "MIRROR_SHOP_BUY");
        CHECK_STR(action.anchor, kKeywordBurn);
        CHECK(controller.dialogVisible());

        // Confirm.
        script.setScreen({{kRefreshKeywordConfirm, {747, 560, 0.95f}}});
        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.anchor, kRefreshKeywordConfirm);

        // Confirm gone -> Verify succeeds (settle wait, then the budget is
        // spent: the keyword refresh is never tapped again this visit).
        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kRefreshKeyword, {1100, 121, 0.95f}},
                          {"mirror/shop/refresh_assets", {956, 121, 0.95f}}});
        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.action, "wait");
        CHECK_STR(action.state, "MIRROR_SHOP_BUY");

        // Boundary 400 >= 200: the normal refresh is next, not a second
        // keyword refresh.
        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.anchor, "mirror/shop/refresh_assets");

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});
        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    }

    // ---- stuck confirm: three retries, then a blank-corner dismiss with the
    // refresh budget untouched and no `resetAll()`.
    {
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;
        ScriptedOcr ocr;
        const MirrorTeamConfig team = makeTeam();

        controller.setOcrSource(&ocr);
        ocr.values["mirror/shop/my_money_bbox"] = ScriptedOcr::money(400);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kRefreshKeyword, {1100, 121, 0.95f}}});
        ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.anchor, kRefreshKeyword);

        // The dialog never closes: every frame is still dialog-visible, so the
        // visit must never reset.
        script.setScreen({{kRefreshKeywordConfirm, {747, 560, 0.95f}},
                          {kKeywordBurn, {747, 300, 0.95f}}});
        bool dismissed = false;
        for (int tick = 0; tick < 13; ++tick) {
            action =
                controller.step(flatFrame(), team, 1, engine, &script, nullptr);
            CHECK(action.handled);
            if (action.action == "tap" && action.x == 64 && action.y == 36) {
                dismissed = true;
                CHECK(action.anchor.empty());  // blank corner, not a dialog id
            }
        }
        CHECK(dismissed);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kRefreshKeyword, {1100, 121, 0.95f}},
                          {"mirror/shop/refresh_assets", {956, 121, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});
        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        // The stuck dialog blocked keyword refreshing: the normal refresh (or
        // Leave) runs, never another keyword dialog.
        CHECK(action.anchor != kRefreshKeyword);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});
        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    }
}

// ---------------------------------------------------------------------------
// Sell (strategy 0 only): open panel -> item -> confirm -> bounded
// ---------------------------------------------------------------------------

void testSellFlow() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.shop_heal = false;
    team.shop_sell = true;
    team.shop_strategy = 0;
    team.shop_buy = false;
    team.shop_fuse = false;
    team.shop_enhance = false;

    const std::string abandoned =
        "mirror/shop/must_be_abandoned/leave0_fragment1";

    // Main shop: the sell tab is present -> open it.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/sell_gift_assets", {366, 391, 0.95f}}});
    ShopAction action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_SELL");
    CHECK_STR(action.anchor, "mirror/shop/sell_gift_assets");

    // Sell panel: a discardable gift is tapped.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {abandoned, {400, 300, 0.95f}},
                      {"mirror/shop/enhance_and_fuse_and_sell_confirm_assets",
                       {740, 584, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, abandoned);

    // Confirmation.
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor,
              "mirror/shop/enhance_and_fuse_and_sell_confirm_assets");

    // The same gift is still on screen but must NOT be re-tapped.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {abandoned, {400, 300, 0.95f}},
                      {"mirror/shop/return_assets", {1132, 644, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/return_assets");
    CHECK_STR(action.state, "MIRROR_SHOP_SELL");

    // Sell is latched; with buy/fuse/enhance off, Leave takes over.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
}

// Sell is skipped entirely at strategy 1 (normal fusion) and 2 (aggressive).
void testSellSkippedOutsideStrategyZero() {
    for (int strategy : {1, 2}) {
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;

        MirrorTeamConfig team;
        team.shop_heal = false;
        team.shop_sell = true;
        team.shop_strategy = strategy;
        team.shop_buy = false;
        team.shop_fuse = false;
        team.shop_enhance = false;

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {"mirror/shop/sell_gift_assets", {366, 391, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});
        const ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    }
}

// ---------------------------------------------------------------------------
// Enhance: scan-region filter + 24 px de-dup
// ---------------------------------------------------------------------------

void testEnhanceDedup() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;
    const std::string gift =
        "mirror/shop/enhance_gifts/burn";  // archetype 0

    MirrorTeamConfig team;
    team.archetype = 0;
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_fuse = false;
    team.shop_buy = false;
    team.shop_enhance = true;

    // Window in 1280x720: x 659..1132, y 243..513.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/enhance_gifts_assets", {129, 392, 0.95f}}});
    script.setMulti({{gift, {{700, 300, 0.92f}, {800, 300, 0.92f},
                             {100, 100, 0.92f}}}});

    // Frame 1: open the enhancement panel.
    ShopAction action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/enhance_gifts_assets");

    // Frame 2: pick the first in-region gift (the (100,100) one is outside).
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, gift);
    CHECK_EQ(action.x, 700);
    CHECK_EQ(action.y, 300);

    // Frame 3: power-up -> confirm.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/power_up_assets", {805, 586, 0.95f}}});
    script.setMulti({});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/power_up_assets");

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/power_up_confirm_assets", {804, 584, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/power_up_confirm_assets");

    // Frame 5: (700,300) is now de-duped; the next pick is (800,300).
    script.setScreen({{kShopCoins, {551, 137, 0.95f}}});
    script.setMulti({{gift, {{700, 300, 0.92f}, {800, 300, 0.92f}}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, gift);
    CHECK_EQ(action.x, 800);
    CHECK_EQ(action.y, 300);

    // Power-up + confirm again.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/power_up_assets", {805, 586, 0.95f}}});
    script.setMulti({});
    controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/power_up_confirm_assets", {804, 584, 0.95f}}});
    controller.step(flatFrame(), team, 1, engine, &script, nullptr);

    // Frame 7: everything in-region is de-duped -> two stale ticks latch the
    // close, then Enhance ends and Leave takes over.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    script.setMulti({{gift, {{700, 300, 0.92f}, {800, 300, 0.92f}}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.action, "wait");
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.action, "wait");
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
}

/// Live Enhance gifts sit low on screen (y ≈ 570-630 at 720p). The scan must
/// reach them, `power_up_confirm` is only probed after `power_up`, and the
/// panel is closed cleanly before Leave.
void testEnhanceScanGridAndClose() {
    constexpr const char* kEnhanceEntry = "mirror/shop/enhance_gifts_assets";
    constexpr const char* kSortButton = "mirror/shop/sort_button_assets";
    constexpr const char* kPowerUp = "mirror/shop/power_up_assets";
    constexpr const char* kPowerUpConfirm = "mirror/shop/power_up_confirm_assets";
    const std::string gift = "mirror/shop/enhance_gifts/burn";

    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 0;
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_fuse = false;
    team.shop_enhance = true;

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    // Open the panel.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kEnhanceEntry, {129, 392, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    script.setMulti({});
    ShopAction action = step();
    CHECK_STR(action.anchor, kEnhanceEntry);

    // Inside: sort once (button, then the +200*scale row). `power_up_confirm`
    // is on screen but must be ignored until a gift was powered up.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kSortButton, {1110, 155, 0.95f}},
                      {kPowerUpConfirm, {804, 584, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    script.setMulti({{gift, {{800, 600, 0.92f}}}});
    action = step();
    CHECK_STR(action.anchor, kSortButton);
    CHECK_EQ(action.x, 1110);
    CHECK_EQ(action.y, 155);

    action = step();
    CHECK_STR(action.anchor, kSortButton);
    CHECK_EQ(action.x, 1110);
    CHECK_EQ(action.y, 255);  // +200 * (720/1440)

    // The live lower grid (y=600) is inside the widened scan region.
    action = step();
    CHECK_STR(action.anchor, gift);
    CHECK_EQ(action.x, 800);
    CHECK_EQ(action.y, 600);

    // Select -> power up -> confirm (in that order).
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPowerUp, {805, 586, 0.95f}},
                      {kPowerUpConfirm, {804, 584, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    script.setMulti({});
    action = step();
    CHECK_STR(action.anchor, kPowerUp);

    action = step();
    CHECK_STR(action.anchor, kPowerUpConfirm);

    // Nothing left: two stale ticks latch the close, then `return_assets`
    // leaves the panel before Leave.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPowerUp, {805, 586, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    action = step();
    CHECK_STR(action.action, "wait");
    action = step();
    CHECK_STR(action.action, "wait");

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPowerUp, {805, 586, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kReturn);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    action = step();
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
}

// ---------------------------------------------------------------------------
// Fuse: never trusts `fuse_label`, requires the real panel, bounded pass
// ---------------------------------------------------------------------------

/// The shelf renders three vertical dividers that match the 14x44
/// `fuse_label` crop. None of them may ever be tapped or mistaken for the
/// fusion panel.
void testFuseRequiresPanelBeforePicking() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 1;  // bleed
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_enhance = false;
    team.shop_fuse = true;
    team.shop_strategy = 1;

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseGift, {248, 392, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    script.setMulti({{kFuseLabel,
                      {{120, 260, 0.92f}, {420, 260, 0.92f}, {720, 260, 0.92f}}}});

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    // The only legitimate entry is `fuse_gift_assets`, never `fuse_label`.
    int open_taps = 0;
    for (int tick = 0; tick < 10; ++tick) {
        const ShopAction action = step();
        CHECK(action.anchor != kFuseLabel);
        if (action.anchor == kFuseGift && action.action == "tap") ++open_taps;
        if (action.state == "MIRROR_SHOP_LEAVE") break;
    }
    CHECK_EQ(open_taps, 4);  // bounded open retries
}

/// No `fuse_ego_gift_assets` inside the panel: the cycle times out, the panel
/// is dismissed, and Enhance/Leave take over instead of looping the shelf.
void testFuseMissingButtonBounded() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 1;  // bleed
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_enhance = false;
    team.shop_fuse = true;
    team.shop_strategy = 1;

    const std::string abandoned =
        "mirror/shop/must_be_abandoned/leave0_fragment1";

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseGift, {248, 392, 0.95f}}});
    script.setMulti({});
    ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kFuseGift);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseToSelect, {367, 330, 0.95f}},
                      {"mirror/shop/keyword/keyword_bleed", {300, 320, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/keyword/keyword_bleed");

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kFuseConfirm);

    // Three copies of the same discardable gift (multi-target) are selected,
    // then the panel has no fuse button at all: the cycle must time out,
    // dismiss the panel a bounded number of times, and hand over to Leave.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}}});
    script.setMulti({{abandoned,
                      {{900, 300, 0.95f}, {1000, 300, 0.95f},
                       {1100, 300, 0.95f}}}});
    for (int pick = 0; pick < 3; ++pick) {
        action = controller.step(flatFrame(), team, 1, engine, &script,
                                 nullptr);
        CHECK_STR(action.action, "tap");
        CHECK_STR(action.anchor, abandoned);
    }

    int blank_taps = 0;
    int fuse_taps = 0;
    bool reached_leave = false;
    for (int tick = 0; tick < 24; ++tick) {
        action = controller.step(flatFrame(), team, 1, engine, &script,
                                 nullptr);
        if (action.anchor == kFuseEgoGift) ++fuse_taps;
        if (action.anchor.empty() && action.action == "tap") {
            ++blank_taps;
            CHECK_EQ(action.x, 64);  // frame.width * 0.05 at 1280x720
            CHECK_EQ(action.y, 36);
        }
        if (action.state == "MIRROR_SHOP_LEAVE") {
            reached_leave = true;
            break;
        }
    }
    CHECK_EQ(fuse_taps, 0);  // never presses a fuse button that is absent
    CHECK_EQ(blank_taps, 3); // bounded dismissal, not an endless shelf loop
    CHECK(reached_leave);
}

void testFuseBoundedPass() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 1;  // bleed
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_enhance = false;
    team.shop_fuse = true;
    team.shop_strategy = 1;

    const std::string gifts[3] = {
        "mirror/shop/must_be_abandoned/leave0_fragment1",
        "mirror/shop/must_be_abandoned/leave0_fragment2",
        "mirror/shop/must_be_abandoned/leave0_fragment3",
    };
    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    // Each cycle: real panel markers only (no fuse_label shortcut anywhere).
    for (int cycle = 0; cycle < 3; ++cycle) {
        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kFuseGift, {248, 392, 0.95f}}});
        script.setMulti({});
        ShopAction action = step();
        CHECK_STR(action.anchor, kFuseGift);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kFuseToSelect, {367, 330, 0.95f}},
                          {"mirror/shop/keyword/keyword_bleed",
                           {300, 320, 0.95f}}});
        action = step();
        CHECK_STR(action.anchor, "mirror/shop/keyword/keyword_bleed");

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kFuseConfirm, {750, 582, 0.95f}}});
        action = step();
        CHECK_STR(action.anchor, kFuseConfirm);

        // Three distinct discardable gifts (multi-target positions).
        script.setScreen({{kShopCoins, {551, 137, 0.95f}}});
        script.setMulti({{gifts[0], {{900, 300, 0.95f}}},
                         {gifts[1], {{1000, 300, 0.95f}}},
                         {gifts[2], {{1100, 300, 0.95f}}}});
        for (int pick = 0; pick < 3; ++pick) {
            action = step();
            CHECK_STR(action.action, "tap");
            CHECK_STR(action.state, "MIRROR_SHOP_FUSE");
            CHECK_STR(action.anchor, gifts[pick]);
        }
        script.setMulti({});

        // 90% is reached -> press the fuse button.
        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kFuseNinety, {428, 453, 0.95f}},
                          {kFuseEgoGift, {641, 108, 0.95f}}});
        action = step();
        CHECK_STR(action.anchor, kFuseEgoGift);

        // Post-fuse preview uses `enhance_and_fuse_and_sell_confirm_assets`,
        // never the keyword picker's `fuse_gift_confirm_assets`.
        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kPostFuseConfirm, {740, 584, 0.95f}}});
        action = step();
        CHECK_STR(action.anchor, kPostFuseConfirm);
        CHECK(action.anchor != kFuseConfirm);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kEgoConfirm, {602, 531, 0.95f}}});
        action = step();
        CHECK_STR(action.anchor, kEgoConfirm);
    }

    // After 3 successful cycles Fuse latches done -> Leave. No loop.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseGift, {248, 392, 0.95f}},
                      {kEgoConfirm, {602, 531, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    script.setMulti({});
    for (int i = 0; i < 3; ++i) {
        const ShopAction action = step();
        CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    }
}

/// Bug #1 regression: `fuse_gift_confirm_assets` (the ✓) is drawn on the
/// keyword picker before an archetype is chosen. Upstream `enter_fuse` clicks
/// `keyword_<archetype>` first and only then the ✓. The FSM must open the
/// keyword selector and select the archetype before it accepts the confirm.
void testFuseKeywordGatedBeforeConfirm() {
    constexpr const char* kKeywordBleed = "mirror/shop/keyword/keyword_bleed";
    const std::string gift =
        "mirror/shop/must_be_abandoned/leave0_fragment1";

    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 1;  // bleed
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_enhance = false;
    team.shop_fuse = true;
    team.shop_strategy = 1;

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    // Fusion page: the empty keyword slot AND a (greyed) ✓ are both visible.
    // The FSM must tap the slot, never the ✓.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseToSelect, {367, 330, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}}});
    script.setMulti({});
    ShopAction action = step();
    CHECK_STR(action.anchor, kFuseToSelect);
    CHECK(action.anchor != kFuseConfirm);

    // Picker open with the ✓ already painted: the keyword still wins.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}},
                      {kKeywordBleed, {300, 320, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kKeywordBleed);
    CHECK(action.anchor != kFuseConfirm);

    // Only after that keyword tap may the ✓ confirm the selection.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}},
                      {kKeywordBleed, {300, 320, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kFuseConfirm);

    // Picker closed: gift selection starts, and the keyword is not re-tapped.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}}});
    script.setMulti({{gift, {{900, 300, 0.95f}}}});
    action = step();
    CHECK_STR(action.state, "MIRROR_SHOP_FUSE");
    CHECK_STR(action.action, "tap");
    CHECK_STR(action.anchor, gift);
}

/// Three copies of the *same* discardable gift must all be selectable. A
/// single-best `find` re-tapped one tile (de-duped) and never reached three.
void testFusePicksSameGiftThreeTimes() {
    const std::string gift =
        "mirror/shop/must_be_abandoned/leave0_fragment1";

    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 1;  // bleed
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_enhance = false;
    team.shop_fuse = true;
    team.shop_strategy = 1;

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    // Enter the panel and confirm the keyword.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseGift, {248, 392, 0.95f}}});
    script.setMulti({});
    ShopAction action = step();
    CHECK_STR(action.anchor, kFuseGift);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseToSelect, {367, 330, 0.95f}},
                      {"mirror/shop/keyword/keyword_bleed", {300, 320, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, "mirror/shop/keyword/keyword_bleed");

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kFuseConfirm);

    // Same id at three positions (row-major order 900 -> 1000 -> 1100).
    script.setScreen({{kShopCoins, {551, 137, 0.95f}}});
    script.setMulti({{gift,
                      {{1100, 300, 0.95f}, {900, 300, 0.95f},
                       {1000, 300, 0.95f}}}});
    const int expected_x[3] = {900, 1000, 1100};
    for (int pick = 0; pick < 3; ++pick) {
        action = step();
        CHECK_STR(action.anchor, gift);
        CHECK_STR(action.action, "tap");
        CHECK_EQ(action.x, expected_x[pick]);
    }

    // Three picks are enough to press the fuse button.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseEgoGift, {641, 108, 0.95f}}});
    script.setMulti({});
    action = step();
    CHECK_STR(action.anchor, kFuseEgoGift);
}

/// Fewer than three selectable gifts: upstream `len(my_list) <= 2` returns.
/// The FSM must not press Fuse and must leave the panel a bounded way.
void testFuseTooFewGiftsExits() {
    const std::string gift =
        "mirror/shop/must_be_abandoned/leave0_fragment1";

    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 1;  // bleed
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_enhance = false;
    team.shop_fuse = true;
    team.shop_strategy = 1;

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseGift, {248, 392, 0.95f}}});
    script.setMulti({});
    ShopAction action = step();
    CHECK_STR(action.anchor, kFuseGift);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseToSelect, {367, 330, 0.95f}},
                      {"mirror/shop/keyword/keyword_bleed", {300, 320, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, "mirror/shop/keyword/keyword_bleed");

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kFuseConfirm);

    // Only two gifts exist; the panel anchor stays visible while dismissing.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}}});
    script.setMulti({{gift, {{900, 300, 0.95f}, {1000, 300, 0.95f}}}});
    for (int pick = 0; pick < 2; ++pick) {
        action = step();
        CHECK_STR(action.anchor, gift);
    }
    script.setMulti({});

    int fuse_taps = 0;
    bool reached_leave = false;
    for (int tick = 0; tick < 24; ++tick) {
        action = step();
        if (action.anchor == kFuseEgoGift) ++fuse_taps;
        if (action.state == "MIRROR_SHOP_LEAVE") {
            reached_leave = true;
            break;
        }
    }
    CHECK_EQ(fuse_taps, 0);
    CHECK(reached_leave);
}

/// Live bug: with fewer than three discardable gifts, ExitPanel tapped the
/// panel's own greyed-in `enhance_and_fuse_and_sell_confirm_assets` ✓ three
/// times instead of closing Fusion, so Enhance timed out and Leave looped on a
/// confirm mark. The panel must be closed with `return_assets` (or the blank
/// corner) and the greyed ✓ must never be pressed.
void testFuseExitNeverTapsConfirmCheckmark() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 1;  // bleed
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_enhance = false;
    team.shop_fuse = true;
    team.shop_strategy = 1;

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    const std::string gift =
        "mirror/shop/must_be_abandoned/leave0_fragment1";

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseGift, {248, 392, 0.95f}}});
    script.setMulti({});
    ShopAction action = step();
    CHECK_STR(action.anchor, kFuseGift);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseToSelect, {367, 330, 0.95f}},
                      {"mirror/shop/keyword/keyword_bleed", {300, 320, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, "mirror/shop/keyword/keyword_bleed");

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kFuseConfirm);

    // Only one selectable gift. The fusion panel keeps the greyed ✓ and the
    // bottom-right return button on screen.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPostFuseConfirm, {765, 584, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti({{gift, {{900, 300, 0.95f}}}});
    action = step();
    CHECK_STR(action.anchor, gift);

    int confirm_taps = 0;
    int return_taps = 0;
    bool reached_leave = false;
    for (int tick = 0; tick < 32; ++tick) {
        action = step();
        if (action.anchor == kPostFuseConfirm) ++confirm_taps;
        if (action.anchor == kReturn) ++return_taps;
        if (action.state == "MIRROR_SHOP_LEAVE") {
            reached_leave = true;
            break;
        }
    }
    CHECK_EQ(confirm_taps, 0);  // never the greyed panel ✓
    CHECK(return_taps >= 1);    // closed via the shop return button
    CHECK(reached_leave);
}

/// Live bug: only one fusion gift was found although the player owned several
/// discardable archetype gifts. `fuse_useless_gifts` also scans
/// `shop_sell_list` via the in-panel `enhance_gifts/<system>` icons; and the
/// team's own archetype must stay protected while `keep_archetype_gifts` is on.
void testFusePicksDiscardArchetypeGifts() {
    const auto enterPanel = [](MirrorShopController& controller,
                               MirrorTeamConfig& team, AnchorEngine& engine,
                               ScriptedAnchors& script) {
        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kFuseGift, {248, 392, 0.95f}}});
        script.setMulti({});
        (void)controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kFuseToSelect, {367, 330, 0.95f}},
                          {"mirror/shop/keyword/keyword_bleed",
                           {300, 320, 0.95f}}});
        (void)controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kFuseConfirm, {750, 582, 0.95f}}});
        (void)controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    auto makeTeam = [] {
        MirrorTeamConfig team;
        team.archetype = 1;  // bleed
        team.shop_heal = false;
        team.shop_sell = false;
        team.shop_buy = false;
        team.shop_enhance = false;
        team.shop_fuse = true;
        team.shop_strategy = 1;
        team.keep_archetype_gifts = true;
        return team;
    };

    // ---- (a) a discarded archetype (burn) is a valid fusion input.
    {
        AnchorEngine engine;
        MirrorShopController controller;
        controller.loadRules(
            buildAssetsDir());
        ScriptedAnchors script;
        MirrorTeamConfig team = makeTeam();
        team.discard_gift_archetypes = {0};  // burn

        enterPanel(controller, team, engine, script);
        script.setScreen({{kShopCoins, {551, 137, 0.95f}}});
        script.setMulti(
            {{"mirror/shop/enhance_gifts/burn",
              {{900, 300, 0.95f}, {1000, 300, 0.95f}, {1100, 300, 0.95f}}}});
        const int expected_x[3] = {900, 1000, 1100};
        for (int pick = 0; pick < 3; ++pick) {
            const ShopAction action =
                controller.step(flatFrame(), team, 1, engine, &script,
                                nullptr);
            CHECK_STR(action.anchor, "mirror/shop/enhance_gifts/burn");
            CHECK_STR(action.action, "tap");
            CHECK_EQ(action.x, expected_x[pick]);
        }
    }

    // ---- (b) the team's own archetype is never burned while it is protected
    // (keep_archetype_gifts, normal strategy).
    {
        AnchorEngine engine;
        MirrorShopController controller;
        controller.loadRules(
            buildAssetsDir());
        ScriptedAnchors script;
        MirrorTeamConfig team = makeTeam();
        team.discard_gift_archetypes = {1};  // own bleed, malformed config

        enterPanel(controller, team, engine, script);
        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});
        script.setMulti({{kEnhanceGiftBleed,
                          {{900, 300, 0.95f}, {1000, 300, 0.95f}}}});
        int own_gift_taps = 0;
        bool reached_leave = false;
        for (int tick = 0; tick < 32; ++tick) {
            const ShopAction action =
                controller.step(flatFrame(), team, 1, engine, &script,
                                nullptr);
            if (action.anchor == kEnhanceGiftBleed) ++own_gift_taps;
            if (action.state == "MIRROR_SHOP_LEAVE") {
                reached_leave = true;
                break;
            }
        }
        CHECK_EQ(own_gift_taps, 0);
        CHECK(reached_leave);
    }
}

// ---------------------------------------------------------------------------
// Fusion: strict right-side ROI, own-archetype protection, 2+ picks gate
// ---------------------------------------------------------------------------

MirrorTeamConfig fuseTestTeam(int archetype, std::vector<int> discard) {
    MirrorTeamConfig team;
    team.archetype = archetype;
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_enhance = false;
    team.shop_fuse = true;
    team.shop_strategy = 1;
    team.keep_archetype_gifts = true;
    team.discard_gift_archetypes = std::move(discard);
    return team;
}

/// Walk shelf -> fusion tab -> keyword -> ✓ into the gift-picking phase.
void enterFusionPanel(MirrorShopController& controller, MirrorTeamConfig& team,
                      AnchorEngine& engine, ScriptedAnchors& script) {
    const std::string keyword =
        "mirror/shop/keyword/keyword_" +
        std::string(MirrorTeamConfig::archetypeName(team.archetype));

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseGift, {248, 392, 0.95f}}});
    script.setMulti({});
    ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kFuseGift);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseToSelect, {367, 330, 0.95f}},
                      {keyword, {300, 320, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, keyword);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseConfirm, {750, 582, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kFuseConfirm);
}

/// Live bug #2: `enhance_gifts/<discardable>` cross-matched the left fusion
/// altar (`[536, 387]`) and out-of-list tiles. Only hits inside the right-hand
/// inventory may be tapped or counted toward `fuse_picks`.
void testFuseRejectsLeftAltarAndOutOfRoi() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(0, {8});  // burn team, discard pierce

    enterFusionPanel(controller, team, engine, script);

    // Two in-panel controls are visible while the bogus matches exist.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseNinety, {454, 466, 0.97f}},
                      {kFuseEgoGift, {637, 106, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti(
        {{kEnhancePierce,
          {{536, 387, 0.99f},  // left fusion altar (live bogus pick)
           {300, 300, 0.99f},  // outside the right-hand list
           {1000, 300, 0.99f}}}});

    const ShopAction first =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(first.anchor, kEnhancePierce);
    CHECK_STR(first.action, "tap");
    CHECK_EQ(first.x, 1000);
    CHECK_EQ(first.y, 300);

    int fuse_taps = 0;
    bool tapped_altar = false;
    bool tapped_outside = false;
    bool reached_leave = false;
    for (int tick = 0; tick < 24; ++tick) {
        const ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        if (action.anchor == kFuseEgoGift && action.action == "tap") ++fuse_taps;
        if (action.action == "tap" && action.x == 536 && action.y == 387) {
            tapped_altar = true;
        }
        if (action.action == "tap" && action.x == 300 && action.y == 300) {
            tapped_outside = true;
        }
        if (action.state == "MIRROR_SHOP_LEAVE") {
            reached_leave = true;
            break;
        }
    }
    CHECK(!tapped_altar);
    CHECK(!tapped_outside);
    CHECK_EQ(fuse_taps, 0);  // only one genuine pick -> never Fuse
    CHECK(reached_leave);
}

/// Live bug #1: `fuse_90%_assets` is painted on the panel before enough gifts
/// are truly selected. With zero or a single genuine pick the Fuse button must
/// never be pressed, even when it and the 90 % plate are visible.
void testFuseNeverPressesBelowTwoPicks() {
    constexpr const char* kBurnGift = "mirror/shop/enhance_gifts/burn";

    for (int gifts = 0; gifts <= 1; ++gifts) {
        AnchorEngine engine;
        MirrorShopController controller;
        controller.loadRules(
            buildAssetsDir());
        ScriptedAnchors script;
        MirrorTeamConfig team = fuseTestTeam(1, {0});  // bleed team, discard burn

        enterFusionPanel(controller, team, engine, script);

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kFuseNinety, {454, 466, 0.97f}},
                          {kFuseEgoGift, {637, 106, 0.95f}},
                          {kReturn, {1132, 644, 0.95f}}});
        // One eligible tile for the 1-pick case, none for the 0-pick case.
        script.setMulti({{kBurnGift, {{1000, 300, 0.97f}}}});
        if (gifts == 0) script.setMulti({});

        int picks = 0;
        int fuse_taps = 0;
        bool reached_leave = false;
        for (int tick = 0; tick < 28; ++tick) {
            const ShopAction action =
                controller.step(flatFrame(), team, 1, engine, &script, nullptr);
            if (action.anchor == kBurnGift && action.action == "tap") {
                ++picks;
            }
            if (action.anchor == kFuseEgoGift && action.action == "tap") {
                ++fuse_taps;
            }
            if (action.state == "MIRROR_SHOP_LEAVE") {
                reached_leave = true;
                break;
            }
            // Only the requested number of genuine gifts exists: after the
            // first tap the tile is spent.
            if (gifts == 1 && picks >= 1) script.setMulti({});
        }
        CHECK_EQ(picks, gifts);
        CHECK_EQ(fuse_taps, 0);
        CHECK(reached_leave);
    }
}

/// Own-archetype gifts and their `fusion_result` formulas are never generic
/// fusion fodder, even when a discardable template cross-matches their tile.
void testFuseProtectsOwnArchetypeAndFormulaTiles() {
    constexpr const char* kBurnOwn = "mirror/shop/enhance_gifts/burn";
    constexpr const char* kBurnFormula = "mirror/shop/fusion_result/burn_1";

    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(0, {8});  // burn team, discard pierce

    enterFusionPanel(controller, team, engine, script);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    // pierce cross-matches three tiles; two of them are really a Burn gift and
    // a Burn formula result.
    script.setMulti({{kEnhancePierce,
                      {{900, 300, 0.90f}, {1000, 300, 0.90f},
                       {1100, 300, 0.90f}}},
                     {kBurnOwn, {{1000, 300, 0.95f}}},
                     {kBurnFormula, {{1100, 300, 0.95f}}}});

    const ShopAction first =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(first.anchor, kEnhancePierce);
    CHECK_EQ(first.x, 900);

    int own_taps = 0;
    int formula_taps = 0;
    bool reached_leave = false;
    for (int tick = 0; tick < 24; ++tick) {
        const ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        if (action.anchor == kBurnOwn && action.action == "tap") ++own_taps;
        if (action.anchor == kBurnFormula && action.action == "tap") {
            ++formula_taps;
        }
        if (action.state == "MIRROR_SHOP_LEAVE") {
            reached_leave = true;
            break;
        }
    }
    CHECK_EQ(own_taps, 0);
    CHECK_EQ(formula_taps, 0);
    CHECK(reached_leave);
}

/// Two genuine picks + a visible 90 % plate are enough (the game's minimum),
/// but three picks keep taking priority while another fresh tile exists.
void testFuseTwoGenuinePicksWithNinetyPressesFuse() {
    constexpr const char* kBurnGift = "mirror/shop/enhance_gifts/burn";

    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(1, {0});  // bleed team, discard burn

    enterFusionPanel(controller, team, engine, script);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseNinety, {454, 466, 0.97f}},
                      {kFuseEgoGift, {637, 106, 0.95f}}});
    script.setMulti({{kBurnGift,
                      {{900, 300, 0.97f}, {1000, 300, 0.97f}}}});

    ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kBurnGift);
    CHECK_EQ(action.x, 900);

    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kBurnGift);
    CHECK_EQ(action.x, 1000);

    // No third tile: the 90 % plate (2 picks) unlocks the Fuse button.
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kFuseEgoGift);
    CHECK_STR(action.action, "tap");

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPostFuseConfirm, {740, 584, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kPostFuseConfirm);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kEgoConfirm, {602, 531, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kEgoConfirm);
}

// ---------------------------------------------------------------------------
// System/formula fusion (`fuse_system_gifts`, `in_shop.py:683-782`)
// ---------------------------------------------------------------------------

constexpr const char* kEnhanceGiftBurn = "mirror/shop/enhance_gifts/burn";
constexpr const char* kBurnFormula = "mirror/shop/fusion_result/burn_1";
constexpr const char* kAbandoned1 =
    "mirror/shop/must_be_abandoned/leave0_fragment1";

/// >= 2 `fuse_label` dividers + an own-archetype `fusion_result` card above the
/// bottom divider: tap that ONE recipe card (no 3-gift selection and no
/// `fuse_ego_gift_assets`), confirm `enhance_and_fuse_and_sell_confirm_assets`,
/// then collect `ego_gift_get_confirm_assets`.
void testFuseSystemFormulaRecipe() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(0, {8});  // burn team, discard pierce

    enterFusionPanel(controller, team, engine, script);

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    // `fuse_label` sits at x=630 (~0.492 * 1280), left of column 1's centre:
    // it must still be recognised inside the right-hand list region.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti({{kFuseLabel, {{630, 200, 0.92f}, {630, 380, 0.92f}}},
                     {kBurnFormula, {{704, 300, 0.95f}}}});

    ShopAction action = step();
    CHECK(action.anchor != kBurnFormula);
    action = step();
    CHECK(action.anchor != kBurnFormula);
    action = step();
    CHECK_STR(action.state, "MIRROR_SHOP_FUSE");
    CHECK_STR(action.action, "tap");
    CHECK_STR(action.anchor, kBurnFormula);
    CHECK_EQ(action.x, 704);
    CHECK_EQ(action.y, 300);
    CHECK(action.anchor != kFuseEgoGift);

    // Tapping the recipe card opens the preview confirm directly.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPostFuseConfirm, {740, 584, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kPostFuseConfirm);
    CHECK_STR(action.action, "tap");
    CHECK(action.anchor != kFuseEgoGift);

    // Collect the crafted formula gift.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kEgoConfirm, {602, 531, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kEgoConfirm);
    CHECK_STR(action.action, "tap");
    CHECK(action.anchor != kFuseEgoGift);

    // After collection it re-checks the panel; with no recipe left it exits.
    script.setMulti({{kFuseLabel, {{630, 200, 0.92f}, {630, 380, 0.92f}}}});
    int extra_formula_taps = 0;
    int fuse_button_taps = 0;
    bool reached_leave = false;
    for (int tick = 0; tick < 16; ++tick) {
        action = step();
        if (action.anchor == kBurnFormula && action.action == "tap") {
            ++extra_formula_taps;
        }
        if (action.anchor == kFuseEgoGift && action.action == "tap") {
            ++fuse_button_taps;
        }
        if (action.state == "MIRROR_SHOP_LEAVE") {
            reached_leave = true;
            break;
        }
    }
    CHECK_EQ(extra_formula_taps, 0);
    CHECK_EQ(fuse_button_taps, 0);
    CHECK(reached_leave);
}

/// Priority 2 fallback: >= 2 dividers and no `fusion_result` sprite, but an
/// own-archetype gift icon above the bottom divider -> tap it, confirm, collect.
void testFuseSystemFallbackOwnGiftAboveDivider() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(0, {8});  // burn team, discard pierce

    enterFusionPanel(controller, team, engine, script);

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti({{kFuseLabel, {{630, 200, 0.92f}, {630, 380, 0.92f}}},
                     {kEnhanceGiftBurn, {{704, 300, 0.95f}}}});

    ShopAction action = step();
    CHECK(action.anchor != kEnhanceGiftBurn);
    action = step();
    CHECK(action.anchor != kEnhanceGiftBurn);
    action = step();
    CHECK_STR(action.state, "MIRROR_SHOP_FUSE");
    CHECK_STR(action.action, "tap");
    CHECK_STR(action.anchor, kEnhanceGiftBurn);
    CHECK_EQ(action.x, 704);
    CHECK_EQ(action.y, 300);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPostFuseConfirm, {740, 584, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kPostFuseConfirm);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kEgoConfirm, {602, 531, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    action = step();
    CHECK_STR(action.anchor, kEgoConfirm);
    CHECK_STR(action.action, "tap");
}

/// Only one distinct `fuse_label` divider (duplicates on the same row merge):
/// there is no craftable formula section, so neither the own-archetype gift
/// nor its formula result may ever be tapped.
void testFuseSystemNeedsTwoDividers() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(0, {8});  // burn team, discard pierce

    enterFusionPanel(controller, team, engine, script);

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    // Two detections of the same divider row (y=200 and y=215 are within the
    // 35 px de-duplication window at 720p) -> only one distinct divider.
    script.setMulti({{kFuseLabel, {{630, 200, 0.92f}, {640, 215, 0.92f}}},
                     {kEnhanceGiftBurn, {{704, 300, 0.95f}}},
                     {kBurnFormula, {{704, 400, 0.95f}}}});

    int own_taps = 0;
    int formula_taps = 0;
    bool reached_leave = false;
    for (int tick = 0; tick < 20; ++tick) {
        const ShopAction action = step();
        if (action.anchor == kEnhanceGiftBurn && action.action == "tap") {
            ++own_taps;
        }
        if (action.anchor == kBurnFormula && action.action == "tap") {
            ++formula_taps;
        }
        if (action.state == "MIRROR_SHOP_LEAVE") {
            reached_leave = true;
            break;
        }
    }
    CHECK_EQ(own_taps, 0);
    CHECK_EQ(formula_taps, 0);
    CHECK(reached_leave);
}

/// With >= 2 dividers, a `fusion_result` card BELOW the bottom divider is never
/// crafted; generic discardable fusion likewise only picks tiles below it.
void testFuseSystemIgnoresBelowDividerAndGenericProtectsTop() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(0, {8});  // burn team, discard pierce

    enterFusionPanel(controller, team, engine, script);

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti(
        {{kFuseLabel, {{630, 200, 0.92f}, {630, 380, 0.92f}}},
         {kBurnFormula, {{704, 480, 0.95f}}},  // below the dividing line
         {kAbandoned1,
          {{704, 300, 0.95f},  // above the divider: protected from generic fuse
           {900, 480, 0.95f}}}});

    const ShopAction pick = step();
    CHECK_STR(pick.anchor, kAbandoned1);
    CHECK_STR(pick.action, "tap");
    CHECK_EQ(pick.x, 900);
    CHECK_EQ(pick.y, 480);

    int above_taps = 0;
    int formula_taps = 0;
    int below_taps = 0;
    bool reached_leave = false;
    for (int tick = 0; tick < 24; ++tick) {
        const ShopAction action = step();
        if (action.anchor == kAbandoned1 && action.action == "tap") {
            if (action.x == 704 && action.y == 300) ++above_taps;
            if (action.x == 900 && action.y == 480) ++below_taps;
        }
        if (action.anchor == kBurnFormula && action.action == "tap") {
            ++formula_taps;
        }
        if (action.state == "MIRROR_SHOP_LEAVE") {
            reached_leave = true;
            break;
        }
    }
    CHECK_EQ(above_taps, 0);
    CHECK_EQ(below_taps, 0);
    CHECK_EQ(formula_taps, 0);
    CHECK(reached_leave);
}

/// After generic fusion scrolled the list down, the system-fusion phase scrolls
/// it back UP (`gifts_list_block`, `dy = -500 * scale`) before inspecting the
/// `fuse_label` dividers or crafting anything.
void testFuseSystemScrollsUpAfterUselessFusion() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(0, {8});  // burn team, discard pierce

    enterFusionPanel(controller, team, engine, script);

    auto step = [&] {
        return controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    };

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kGiftsListBlock, {1200, 300, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti({{kFuseLabel, {{630, 200, 0.92f}, {630, 380, 0.92f}}},
                     {kBurnFormula, {{704, 300, 0.95f}}}});

    // Generic fusion's first move is the downward drag (`dy = +500 * scale`).
    ShopAction action = step();
    CHECK_STR(action.anchor, kGiftsListBlock);
    CHECK_STR(action.action, "swipe");
    CHECK_EQ(action.x, 1200);
    CHECK_EQ(action.y, 300);
    CHECK_EQ(action.x2, 1200);
    CHECK_EQ(action.y2, 550);

    int scroll_ups = 0;
    int premature_formula_taps = 0;
    for (int tick = 0; tick < 10; ++tick) {
        action = step();
        if (action.anchor == kGiftsListBlock && action.action == "swipe") {
            // Scroll back UP: `dy = -500 * scale` = -250 at 720p.
            CHECK_EQ(action.x2, action.x);
            CHECK_EQ(action.y2, action.y - 250);
            ++scroll_ups;
            break;
        }
        if (action.anchor == kBurnFormula && action.action == "tap") {
            ++premature_formula_taps;
        }
    }
    CHECK_EQ(scroll_ups, 1);
    CHECK_EQ(premature_formula_taps, 0);

    // Only after the scroll-up is the recipe card above the divider tapped.
    action = step();
    CHECK_STR(action.anchor, kBurnFormula);
    CHECK_STR(action.action, "tap");
    CHECK_EQ(action.x, 704);
    CHECK_EQ(action.y, 300);
}

// ---------------------------------------------------------------------------
// Skill replace: 3-coin selection by mode
// ---------------------------------------------------------------------------

void testSkillReplaceThreeCoins() {
    struct Case {
        int mode;
        int expected_x;
    };
    // Upstream `select_mode = 2 - mode` over coins sorted by ascending x.
    const Case cases[] = {
        {0, 700},  // 1->3: rightmost coin
        {1, 500},  // 2->3: middle coin
        {2, 300},  // 1->2: leftmost coin
        {3, 500},  // "all 3": (1, 0) -> middle, then leftmost
        {4, 300},  // "all 3": (0, 1) -> leftmost, then middle
    };

    for (const Case& c : cases) {
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;

        MirrorTeamConfig team;
        team.skill_replace_enabled = true;
        team.skill_replace_mode = c.mode;
        team.shop_heal = false;
        team.shop_sell = false;
        team.shop_buy = false;
        team.shop_fuse = false;
        team.shop_enhance = false;

        // Coins deliberately not in x order: sorting must happen in the FSM.
        script.setScreen({
            {kShopCoins, {551, 137, 0.95f}},
            {"mirror/shop/skill_replacement_assets", {621, 317, 0.95f}},
            {"mirror/shop/skill_replacement_confirm_assets", {755, 535, 0.95f}},
        });
        script.setMulti({
            {"mirror/shop/skill_replacement_coins",
             {{500, 200, 0.92f}, {300, 200, 0.92f}, {700, 200, 0.92f}}},
        });

        const ShopAction pick =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(pick.state, "MIRROR_SHOP_SKILL_REPLACE");
        CHECK_STR(pick.anchor, "mirror/shop/skill_replacement_coins");
        CHECK_EQ(pick.x, c.expected_x);

        // Confirm (retry once), then the return button.
        const ShopAction confirm =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(confirm.anchor, "mirror/shop/skill_replacement_confirm_assets");
        const ShopAction retry =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(retry.anchor, "mirror/shop/skill_replacement_confirm_assets");

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {"mirror/shop/ID_skill_replace_search_return_assets",
                           {1131, 648, 0.95f}}});
        script.setMulti({});
        const ShopAction back =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(back.anchor, "mirror/shop/ID_skill_replace_search_return_assets");
    }
}

/// Entry tap is `y - 100*scale` (50 px at 720p), capped at two taps; the coin
/// walk follows upstream `select_mode = 2 - mode` for modes 0..4.
void testSkillReplaceOffsetAndModeSequence() {
    constexpr const char* kSkillEntry = "mirror/shop/skill_replacement_assets";
    constexpr const char* kSkillCoins = "mirror/shop/skill_replacement_coins";

    {
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;

        MirrorTeamConfig team;
        team.skill_replace_enabled = true;
        team.shop_heal = false;
        team.shop_sell = false;
        team.shop_buy = false;
        team.shop_fuse = false;
        team.shop_enhance = false;

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kSkillEntry, {621, 317, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});

        ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.anchor, kSkillEntry);
        CHECK_EQ(action.x, 621);
        CHECK_EQ(action.y, 267);  // 317 - 50

        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.anchor, kSkillEntry);
        CHECK_EQ(action.y, 267);

        // Third tap is refused: the slot is skipped and Leave takes over.
        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    }

    struct Case {
        int mode;
        int first_x;
        int second_x;  // 0 = no second pick
    };
    const Case cases[] = {
        {0, 700, 0},
        {1, 500, 0},
        {2, 300, 0},
        {3, 500, 300},
        {4, 300, 500},
    };

    for (const Case& c : cases) {
        AnchorEngine engine;
        MirrorShopController controller;
        ScriptedAnchors script;

        MirrorTeamConfig team;
        team.skill_replace_enabled = true;
        team.skill_replace_mode = c.mode;
        team.shop_heal = false;
        team.shop_sell = false;
        team.shop_buy = false;
        team.shop_fuse = false;
        team.shop_enhance = false;

        script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                          {kLeave, {1132, 647, 0.95f}}});
        script.setMulti({{kSkillCoins,
                          {{500, 200, 0.92f}, {300, 200, 0.92f},
                           {700, 200, 0.92f}}}});

        ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.anchor, kSkillCoins);
        CHECK_EQ(action.x, c.first_x);

        if (c.second_x != 0) {
            action =
                controller.step(flatFrame(), team, 1, engine, &script, nullptr);
            CHECK_STR(action.anchor, kSkillCoins);
            CHECK_EQ(action.x, c.second_x);
        }

        action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    }
}

void testSkillReplaceSuperShopSlots() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.skill_replace_enabled = true;
    team.skill_replace_mode = 0;
    team.shop_heal = false;
    team.shop_sell = false;
    team.shop_buy = false;
    team.shop_fuse = false;
    team.shop_enhance = false;

    // Super shop: first normal slot already purchased -> go for slot 2.
    script.setScreen({
        {kShopCoins, {551, 137, 0.95f}},
        {"mirror/shop/super_shop_assets", {256, 124, 0.95f}},
        {"mirror/shop/ID_skill_replace_1_purchased_assets", {400, 300, 0.95f}},
        {"mirror/shop/super_shop_skill_replacement_2_assets", {800, 300, 0.95f}},
    });
    const ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/super_shop_skill_replacement_2_assets");
}

// ---------------------------------------------------------------------------
// Leave
// ---------------------------------------------------------------------------

void testLeaveConfirm() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.ignore_shop[0] = true;  // force Leave immediately

    // The leave button is tapped first. The confirmation ✓ is never accepted
    // before that, even when it is already on screen.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeaveConfirm, {728, 492, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    ShopAction action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    CHECK_STR(action.anchor, kLeave);

    // Now that leave was clicked, the confirmation dialog is confirmed.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeaveConfirm, {728, 492, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kLeaveConfirm);

    // Then the leave button itself.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kLeave);

    // Neither visible -> bounded wait, never a tap.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.action, "wait");
    CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
}

/// Live bug: `leave_shop_confirm_assets` is a tiny generic ✓ that also matches
/// the greyed-in confirm of an open Fusion/Enhance panel. Leave must never
/// press it before `leave_assets` was actually tapped; while an unknown panel
/// covers the leave button it closes the panel with `return_assets` instead.
void testLeaveNeverTapsConfirmBeforeLeaveButton() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.ignore_shop[0] = true;  // force Leave immediately

    // A sub-panel is open: its ✓ matches `leave_shop_confirm_assets` but the
    // leave button is not rendered. Only the panel's return button is legal.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeaveConfirm, {728, 492, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    for (int tick = 0; tick < 3; ++tick) {
        const ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK_STR(action.anchor, kReturn);
        CHECK(action.anchor != kLeaveConfirm);
    }

    // The leave button renders: it must be tapped, not the ✓.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeaveConfirm, {728, 492, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kLeave);

    // Only now is the confirmation dialog allowed to be confirmed.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kLeaveConfirm, {728, 492, 0.95f}},
                      {kLeave, {1132, 647, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kLeaveConfirm);
}

/// `leave_waits` must be bounded: after 15 stalled frames the visit resets and
/// `step()` reports `handled == false` so `runMirror()` can recover.
void testLeaveBoundedExit() {
    AnchorEngine engine;
    MirrorShopController controller;
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.ignore_shop[0] = true;  // force Leave immediately
    team.shop_heal = false;
    team.shop_buy = false;
    team.shop_sell = false;
    team.shop_fuse = false;
    team.shop_enhance = false;

    // Shop is visible but neither leave control ever renders.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}}});

    for (int tick = 0; tick < 15; ++tick) {
        const ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK(action.handled);
        CHECK_STR(action.action, "wait");
        CHECK_STR(action.state, "MIRROR_SHOP_LEAVE");
    }
    CHECK(controller.visitActive());

    const ShopAction exhausted =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK(!exhausted.handled);
    CHECK_STR(exhausted.state, "MIRROR_SHOP_LEAVE");
    CHECK(!controller.visitActive());
}

// ---------------------------------------------------------------------------
// Stage ordering: heal -> buy when the optional stages are off
// ---------------------------------------------------------------------------

void testStageOrdering() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.shop_heal = true;
    team.shop_sell = false;
    team.shop_buy = true;
    team.shop_fuse = false;
    team.shop_enhance = false;
    team.max_keyword_refresh = 0;
    team.max_normal_refresh = 0;

    // Main shop page: the heal entry + the shelf are both on screen. Heal
    // runs first (stage order SkillReplace -> Heal -> Sell -> Buy -> ...).
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/heal_sinner/heal_sinner_assets",
                       {169, 473, 0.95f}},
                      {kBuyMust, {400, 300, 0.90f}}});
    ShopAction action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_HEAL");
    CHECK_STR(action.anchor, "mirror/shop/heal_sinner/heal_sinner_assets");

    // Heal panel -> heal-all is tapped, which latches Heal as done.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kHealAll, {1151, 346, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kHealAll);

    // Back on the shop page, Heal stays latched: Buy takes over.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kBuyMust, {400, 300, 0.90f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.state, "MIRROR_SHOP_BUY");
    CHECK_STR(action.anchor, kBuyMust);
}

// ---------------------------------------------------------------------------
// 弃置饰品体系 (discard_gift_archetypes): end-to-end config + sell + fuse
// ---------------------------------------------------------------------------

/// Kotlin `ConfigRepository.encodeTeam` writes `discard_gift_archetypes` as a
/// JSON array of Chinese archetype names (`["流血", ...]`). Both raw UTF-8 and
/// `\uXXXX`-escaped spellings must decode to the same 0..9 indices; the legacy
/// int-array form keeps working.
void testTaskConfigParsesDiscardGiftArchetypes() {
    using aalc::TaskConfig;

    const std::string raw_utf8 =
        "{\"teams_active_queue\":[{\"enabled\":true,\"archetype\":0,"
        "\"discard_gift_archetypes\":[\"流血\",\"震颤\",\"pierce\"]}]}";
    std::string error;
    TaskConfig raw_cfg = TaskConfig::fromJson(raw_utf8, &error);
    CHECK(error.empty());
    CHECK_EQ(raw_cfg.mirror_teams.size(), std::size_t{1});
    if (!raw_cfg.mirror_teams.empty()) {
        CHECK_EQ(raw_cfg.mirror_teams[0].archetype, 0);
        CHECK(raw_cfg.mirror_teams[0].discard_gift_archetypes ==
              (std::vector<int>{1, 2, 8}));
    }

    // 流血 = bleed (1), 打击 = blunt (9).
    const std::string escaped =
        "{\"teams_active_queue\":[{\"enabled\":true,\"archetype\":0,"
        "\"discard_gift_archetypes\":[\"\\u6d41\\u8840\","
        "\"\\u6253\\u51fb\"]}]}";
    TaskConfig escaped_cfg = TaskConfig::fromJson(escaped, &error);
    CHECK(error.empty());
    CHECK_EQ(escaped_cfg.mirror_teams.size(), std::size_t{1});
    if (!escaped_cfg.mirror_teams.empty()) {
        CHECK(escaped_cfg.mirror_teams[0].discard_gift_archetypes ==
              (std::vector<int>{1, 9}));
    }

    const std::string legacy =
        "{\"teams_active_queue\":[{\"enabled\":true,\"archetype\":0,"
        "\"discard_gift_archetypes\":[3,8]}]}";
    TaskConfig legacy_cfg = TaskConfig::fromJson(legacy, &error);
    CHECK(error.empty());
    CHECK_EQ(legacy_cfg.mirror_teams.size(), std::size_t{1});
    if (!legacy_cfg.mirror_teams.empty()) {
        CHECK(legacy_cfg.mirror_teams[0].discard_gift_archetypes ==
              (std::vector<int>{3, 8}));
    }

    // Default (chips untouched) is empty, matching upstream's all-false
    // `system_*` defaults.
    const std::string defaults =
        "{\"teams_active_queue\":[{\"enabled\":true,\"archetype\":0}]}";
    TaskConfig default_cfg = TaskConfig::fromJson(defaults, &error);
    CHECK(error.empty());
    if (!default_cfg.mirror_teams.empty()) {
        CHECK(default_cfg.mirror_teams[0].discard_gift_archetypes.empty());
    }
}

/// Live 12-14 23:39-23:46: generic dialog checkmarks / the full-frame
/// `keyword_<archetype>` crop / the 16x9 sort button matched battle and
/// loading art and started bogus shop visits (`MIRROR_SHOP_BUY` tapping
/// `shop_burn` between `MIRROR_WAIT` frames, then `MIRROR_SHOP_FUSE` waiting
/// for a fusion tab that was never on screen). A non-latched controller must
/// not activate from a dialog anchor alone.
void testShopNotActivatedByDialogAnchorsAlone() {
    const char* const dialog_only[] = {
        "mirror/shop/refresh_keyword_confirm_assets",
        "mirror/shop/keyword/keyword_burn",
        "mirror/shop/sort_button_assets",
        "mirror/shop/enhance_and_fuse_and_sell_confirm_assets",
        "mirror/shop/fuse_gift_confirm_assets",
        "mirror/shop/power_up_confirm_assets",
        "mirror/shop/skill_replacement_confirm_assets",
        "mirror/shop/leave_shop_confirm_assets",
    };
    for (const char* anchor : dialog_only) {
        AnchorEngine engine;
        MirrorShopController controller;
        controller.loadRules(buildAssetsDir());
        ScriptedAnchors script;

        MirrorTeamConfig team;
        team.archetype = 0;
        team.shop_heal = false;
        team.shop_sell = false;
        team.shop_buy = true;
        team.shop_fuse = true;
        team.shop_strategy = 1;
        team.shop_enhance = false;

        script.setScreen({{anchor, {800, 400, 0.95f}}});
        // The shelf badge a false `MIRROR_SHOP_BUY` used to tap.
        script.setMulti({{kShopBurn, {{888, 427, 0.95f}}}});

        const ShopAction action =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        CHECK(!action.handled);
        CHECK(!controller.visitActive());
    }
}

/// Upstream `fuse_useless_gifts` matches `enhance_gifts/<system>` at its
/// default 0.80 threshold. Genuine discardable gifts score 0.81-0.84; they must
/// be picked, while own-archetype tiles stay protected by comparing the
/// own-template score on the same tile.
void testFusePicksBorderlineDiscardScores() {
    constexpr const char* kBurnGift = "mirror/shop/enhance_gifts/burn";
    constexpr const char* kBleedOwn = "mirror/shop/enhance_gifts/bleed";

    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;
    MirrorTeamConfig team = fuseTestTeam(1, {0});  // bleed team, discard burn

    enterFusionPanel(controller, team, engine, script);

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kFuseNinety, {454, 466, 0.97f}},
                      {kFuseEgoGift, {637, 106, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti(
        {{kBurnGift,
          {{900, 300, 0.81f},    // genuine discardable, borderline
           {1000, 300, 0.83f},   // genuine discardable
           {1100, 300, 0.84f},   // cross-match on a real own-bleed tile
           {1200, 300, 0.79f}}}, // below upstream's 0.80 -> rejected
         {kBleedOwn,
          {{900, 300, 0.76f},    // spurious own-template hit, discard wins
           {1000, 300, 0.80f},   // spurious own-template hit, discard wins
           {1100, 300, 0.96f},   // genuine own-archetype gift -> protected
           {1200, 300, 0.95f}}}});

    ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kBurnGift);
    CHECK_STR(action.action, "tap");
    CHECK_EQ(action.x, 900);
    CHECK_EQ(action.y, 300);

    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kBurnGift);
    CHECK_STR(action.action, "tap");
    CHECK_EQ(action.x, 1000);

    // Only two genuine picks: the own-bleed tile and the 0.79 tile are never
    // tapped, and the visible 90 % plate lets the cycle press Fuse.
    int protected_taps = 0;
    int reject_taps = 0;
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kFuseEgoGift);
    CHECK_STR(action.action, "tap");
    for (int tick = 0; tick < 24 && protected_taps == 0 && reject_taps == 0;
         ++tick) {
        const ShopAction next =
            controller.step(flatFrame(), team, 1, engine, &script, nullptr);
        if (next.action == "tap" && next.anchor == kBurnGift &&
            next.x == 1100) {
            ++protected_taps;
        }
        if (next.action == "tap" && next.anchor == kBurnGift &&
            next.x == 1200) {
            ++reject_taps;
        }
        if (next.state == "MIRROR_SHOP_LEAVE") break;
    }
    CHECK_EQ(protected_taps, 0);
    CHECK_EQ(reject_taps, 0);
}

/// Upstream `sell_gifts` sells `shop_sell_list` gifts via
/// `enhance_gifts/<system>` (0.80) before `must_be_abandoned`. The sell FSM
/// previously ignored `discard_gift_archetypes` entirely.
void testSellSellsDiscardArchetypeGifts() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    constexpr const char* kPierce = "mirror/shop/enhance_gifts/pierce";
    constexpr const char* kBurnOwn = "mirror/shop/enhance_gifts/burn";

    MirrorTeamConfig team;
    team.archetype = 0;  // burn
    team.discard_gift_archetypes = {8};  // pierce
    team.shop_heal = false;
    team.shop_sell = true;
    team.shop_strategy = 0;
    team.shop_buy = false;
    team.shop_fuse = false;
    team.shop_enhance = false;

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/sell_gift_assets", {366, 391, 0.95f}}});
    ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, "mirror/shop/sell_gift_assets");

    // Sell panel: a borderline 0.82 pierce gift next to a real burn gift that
    // the pierce template cross-matches at 0.90 (with a 0.97 own score).
    script.setScreen({{kShopCoins, {551, 137, 0.95f}}});
    script.setMulti({{kPierce, {{400, 300, 0.82f}, {500, 300, 0.90f}}},
                     {kBurnOwn, {{400, 300, 0.78f}, {500, 300, 0.97f}}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kPierce);
    CHECK_STR(action.action, "tap");
    CHECK_EQ(action.x, 400);
    CHECK_EQ(action.y, 300);

    // Confirm the sale.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kPostFuseConfirm, {740, 584, 0.95f}}});
    action = controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kPostFuseConfirm);

    // The sold gift is not re-tapped, and the own burn tile at x=500 is
    // protected; with nothing else to sell the return button is tapped.
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti({{kPierce, {{400, 300, 0.82f}, {500, 300, 0.90f}}},
                     {kBurnOwn, {{400, 300, 0.78f}, {500, 300, 0.97f}}}});
    int own_taps = 0;
    for (int tick = 0; tick < 8; ++tick) {
        action = controller.step(flatFrame(), team, 1, engine, &script,
                                 nullptr);
        if (action.action == "tap" && action.x == 500) ++own_taps;
        if (action.anchor == kReturn) break;
    }
    CHECK_EQ(own_taps, 0);
    CHECK_STR(action.anchor, kReturn);
}

/// Upstream skips `white_gossypium` while bleed gifts are on the sell list.
void testSellSkipsWhiteGossypiumForBleedDiscards() {
    AnchorEngine engine;
    MirrorShopController controller;
    controller.loadRules(buildAssetsDir());
    ScriptedAnchors script;

    MirrorTeamConfig team;
    team.archetype = 0;
    team.discard_gift_archetypes = {1};  // bleed
    team.shop_heal = false;
    team.shop_sell = true;
    team.shop_strategy = 0;
    team.shop_buy = false;
    team.shop_fuse = false;
    team.shop_enhance = false;

    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/sell_gift_assets", {366, 391, 0.95f}}});
    (void)controller.step(flatFrame(), team, 1, engine, &script, nullptr);

    const std::string gossypium =
        "mirror/shop/must_be_abandoned/leave2_white_gossypium";
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {gossypium, {400, 300, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    script.setMulti({});
    ShopAction action =
        controller.step(flatFrame(), team, 1, engine, &script, nullptr);
    CHECK_STR(action.anchor, kReturn);  // skipped while bleed is discarded

    // Control: a team not discarding bleed still sells it.
    AnchorEngine control_engine;
    MirrorShopController control;
    control.loadRules(buildAssetsDir());
    MirrorTeamConfig other = team;
    other.discard_gift_archetypes = {8};  // pierce, not bleed
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {"mirror/shop/sell_gift_assets", {366, 391, 0.95f}}});
    (void)control.step(flatFrame(), other, 1, control_engine, &script,
                       nullptr);
    script.setScreen({{kShopCoins, {551, 137, 0.95f}},
                      {gossypium, {400, 300, 0.95f}},
                      {kReturn, {1132, 644, 0.95f}}});
    action = control.step(flatFrame(), other, 1, control_engine, &script,
                          nullptr);
    CHECK_STR(action.anchor, gossypium);
}

}  // namespace

int main() {
    std::printf("aalc shop tests\n");

    testRulesLoading();
    testParseShopCost();
    testNotInShop();
    testPanelAnchorActivates();
    testIgnoreShopGoesStraightToLeave();
    testHealSingleVisitLatch();
    testHealCostGate();
    testBuyMustPurchaseAndRefresh();
    testBuyRefreshSkippedWhenPoor();
    testBuySkipsUnaffordableGiftsAndDoesNotLoop();
    testKeywordRefreshSelectsArchetypeAndVerifies();
    testSellFlow();
    testSellSkippedOutsideStrategyZero();
    testEnhanceDedup();
    testEnhanceScanGridAndClose();
    testFuseRequiresPanelBeforePicking();
    testFuseMissingButtonBounded();
    testFuseBoundedPass();
    testFuseKeywordGatedBeforeConfirm();
    testFusePicksSameGiftThreeTimes();
    testFuseTooFewGiftsExits();
    testFuseExitNeverTapsConfirmCheckmark();
    testFusePicksDiscardArchetypeGifts();
    testFuseRejectsLeftAltarAndOutOfRoi();
    testFuseNeverPressesBelowTwoPicks();
    testFuseProtectsOwnArchetypeAndFormulaTiles();
    testFuseTwoGenuinePicksWithNinetyPressesFuse();
    testFuseSystemFormulaRecipe();
    testFuseSystemFallbackOwnGiftAboveDivider();
    testFuseSystemNeedsTwoDividers();
    testFuseSystemIgnoresBelowDividerAndGenericProtectsTop();
    testFuseSystemScrollsUpAfterUselessFusion();
    testSkillReplaceThreeCoins();
    testSkillReplaceOffsetAndModeSequence();
    testSkillReplaceSuperShopSlots();
    testLeaveConfirm();
    testLeaveNeverTapsConfirmBeforeLeaveButton();
    testLeaveBoundedExit();
    testStageOrdering();
    testTaskConfigParsesDiscardGiftArchetypes();
    testShopNotActivatedByDialogAnchorsAlone();
    testFusePicksBorderlineDiscardScores();
    testSellSellsDiscardArchetypeGifts();
    testSellSkipsWhiteGossypiumForBleedDiscards();

    std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
