// AALC-Android — Mirror Dungeon shop FSM + `assets/rules.json` loader.
//
// See `aalc/mirror_shop.hpp` for the contract. This file is a pure decision
// engine: it never injects input and never reads pixels directly (only through
// AnchorEngine / TaskAnchorSource / OcrEngine seams), so the host CTest suite can
// drive it with scripted screens.

#include "aalc/mirror_shop.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aalc/json_lite.hpp"
#include "aalc/vision.hpp"

namespace aalc {
namespace {

// ---------------------------------------------------------------------------
// Anchor ids (verified against build-assets/assets/anchors.json)
// ---------------------------------------------------------------------------

constexpr const char* kShopCoins = "mirror/shop/shop_coins_assets";
constexpr const char* kReturn = "mirror/shop/return_assets";
constexpr const char* kLeave = "mirror/shop/leave_assets";
constexpr const char* kLeaveConfirm = "mirror/shop/leave_shop_confirm_assets";
constexpr const char* kEgoGiftConfirm =
    "mirror/road_in_mir/ego_gift_get_confirm_assets";
constexpr const char* kPurchase = "mirror/shop/purchase_assets";
constexpr const char* kRefresh = "mirror/shop/refresh_assets";
constexpr const char* kRefreshKeyword = "mirror/shop/refresh_keyword_assets";
constexpr const char* kRefreshKeywordConfirm =
    "mirror/shop/refresh_keyword_confirm_assets";
constexpr const char* kLevelIVToBuy = "mirror/shop/level_IV_to_buy";
constexpr const char* kLevelIIIToBuy = "mirror/shop/level_III_to_buy";

constexpr const char* kHealEntry = "mirror/shop/heal_sinner/heal_sinner_assets";
constexpr const char* kHealAll = "mirror/shop/heal_sinner/heal_all_sinner_assets";
constexpr const char* kHealReturn =
    "mirror/shop/heal_sinner/heal_sinner_return_assets";
constexpr const char* kMyMoneyBBox = "mirror/shop/my_money_bbox";
constexpr const char* kMyMoneyHealBBox = "mirror/shop/my_money_heal_bbox";

constexpr const char* kSellGift = "mirror/shop/sell_gift_assets";
constexpr const char* kSellGiftConfirm = "mirror/shop/sell_gift_confirm_assets";
constexpr const char* kSellConfirm =
    "mirror/shop/enhance_and_fuse_and_sell_confirm_assets";
constexpr const char* kGiftsListBlock = "mirror/shop/gifts_list_block";

constexpr const char* kFuseGift = "mirror/shop/fuse_gift_assets";
constexpr const char* kFuseToSelectKeyword =
    "mirror/shop/fuse_to_select_keyword_assets";
constexpr const char* kFuseNinety = "mirror/shop/fuse_90%_assets";
constexpr const char* kFuseEgoGift = "mirror/shop/fuse_ego_gift_assets";
constexpr const char* kFuseGiftConfirm = "mirror/shop/fuse_gift_confirm_assets";
constexpr const char* kFuseLabel = "mirror/shop/fuse_label";

constexpr const char* kEnhanceEntry = "mirror/shop/enhance_gifts_assets";
constexpr const char* kPowerUp = "mirror/shop/power_up_assets";
constexpr const char* kPowerUpConfirm = "mirror/shop/power_up_confirm_assets";
constexpr const char* kSortButton = "mirror/shop/sort_button_assets";

constexpr const char* kSkillEntry = "mirror/shop/skill_replacement_assets";
constexpr const char* kSkillCoins = "mirror/shop/skill_replacement_coins";
constexpr const char* kSkillConfirm = "mirror/shop/skill_replacement_confirm_assets";
constexpr const char* kSkillReturn = "mirror/shop/ID_skill_replace_search_return_assets";
constexpr const char* kSuperShop = "mirror/shop/super_shop_assets";
constexpr const char* kSuperSkill1 = "mirror/shop/super_shop_skill_replacement_1_assets";
constexpr const char* kSuperSkill2 = "mirror/shop/super_shop_skill_replacement_2_assets";
constexpr const char* kIdSkillSearch = "mirror/shop/ID_skill_search_assets";
constexpr const char* kIdPurchased0 = "mirror/shop/ID_skill_replace_0_purchased_assets";
constexpr const char* kIdPurchased1 = "mirror/shop/ID_skill_replace_1_purchased_assets";
constexpr const char* kIdPurchased2 = "mirror/shop/ID_skill_replace_2_purchased_assets";

/// Anchors that may *start* a shop visit (`in_shop.py`'s shelf and panels).
///
/// Deliberately excludes the generic checkmarks (`enhance_and_fuse_and_sell_confirm_assets`,
/// `fuse_gift_confirm_assets`, `power_up_confirm_assets`,
/// `skill_replacement_confirm_assets`, `leave_shop_confirm_assets` — all
/// 16-30 px) and the full-frame `keyword_<archetype>` / `sort_button` crops.
/// Those kept matching battle and loading art, which latched a bogus shop visit
/// mid-combat (live 12-14 23:39-23:46: `MIRROR_SHOP_BUY` tapped
/// `enhance_gifts/shop_burn` at [888,427] and [440,78] between two
/// `MIRROR_WAIT` frames, then `MIRROR_SHOP_FUSE` waited for a fusion tab that
/// was never on screen). They remain in `dialogVisible()` so an *already open*
/// visit is not reset while a modal covers the shelf.
constexpr const char* kShopEntryAnchors[] = {
    kShopCoins,
    kHealEntry,
    kHealAll,
    kHealReturn,
    kSellGift,
    kFuseGift,
    kEnhanceEntry,
    kPurchase,
    kRefresh,
    kRefreshKeyword,
    kSkillEntry,
    kSkillCoins,
    kSkillReturn,
    kSuperShop,
    kPowerUp,
    kFuseToSelectKeyword,
    kFuseEgoGift,
    kFuseNinety,
};

constexpr const char* kStateSkill = "MIRROR_SHOP_SKILL_REPLACE";
constexpr const char* kStateHeal = "MIRROR_SHOP_HEAL";
constexpr const char* kStateSell = "MIRROR_SHOP_SELL";
constexpr const char* kStateBuy = "MIRROR_SHOP_BUY";
constexpr const char* kStateFuse = "MIRROR_SHOP_FUSE";
constexpr const char* kStateEnhance = "MIRROR_SHOP_ENHANCE";
constexpr const char* kStateLeave = "MIRROR_SHOP_LEAVE";

constexpr int kTapWaitMs = 900;
constexpr int kWaitMs = 700;
constexpr int kSwipeDurationMs = 600;

/// Below this readable Cost the shop is treated as exhausted: the cheapest
/// Mirror Shop gift costs more, so buying (and paying for refreshes) would only
/// bounce off the "Insufficient Cost" popup. Upstream `buy_gifts` always walks
/// the shelf, but Limbus paints an unaffordable price in red, which
/// `priceLooksUnaffordable()` detects per tile; this is the coarse floor.
constexpr int kMinGiftCost = 150;

/// Two failed shelf buys (tap without a `purchase_assets` dialog) mean the rest
/// of the shelf is unaffordable too: stop tapping tiles for this shelf.
constexpr int kMaxShelfBuyFailures = 2;

/// Bounded number of attempts to close the fusion panel (return button first,
/// then blank corner). Matches the old 3-tap dismissal budget.
constexpr int kFuseExitMaxTaps = 3;

/// The fusion panel's gift inventory is the right-hand column. Everything left
/// of this fraction is the fusion altar (the two/three selected-gift slots and
/// the result preview): a tap there deselects/misclicks instead of selecting a
/// new gift. Live phone 12-14 22:25:16 tapped `enhance_gifts/pierce` at
/// `[536, 387]` — the altar, not the list — and the FSM counted it as a third
/// pick. These fractions are of the 1280x720 match frame.
constexpr double kFusionListLeftFrac = 0.51;   ///< 653 px at 720p (keeps col 1 ~709, excludes altar <=580)
constexpr double kFusionListRightFrac = 0.99;  ///< 1267 px
constexpr double kFusionListTopFrac = 0.18;    ///< 130 px (below the Fuse button)
constexpr double kFusionListBottomFrac = 0.97; ///< 698 px

/// The game fuses from two gifts upward, but upstream `fuse_useless_gifts`
/// only ever selects three (`in_shop.py:592-607`: `len(my_list) <= 2` returns).
/// Never press `fuse_ego_gift_assets` with fewer than two *genuinely* selected
/// gifts — live phone burned a cycle with 0-1 real selections because altar /
/// duplicate / own-archetype tiles were counted.
constexpr int kMinFusePicks = 2;
/// Upstream's normal-fusion target (`for sequence in range(3)`).
constexpr int kUpstreamFusePicks = 3;

/// `fuse_label` sits to the left of column 1 (upstream `first_gift = gift[0] +
/// 95 * scale`, `in_shop.py:404`), so the right-hand list ROI for the section
/// dividers starts a little further left than the gift-tile ROI while still
/// excluding the shop shelf dividers on the far left.
constexpr double kFuseLabelLeftFrac = 0.45;   ///< 576 px at 720p
constexpr double kFuseLabelRightFrac = 0.99;  ///< 1267 px
constexpr double kFuseLabelTopFrac = 0.18;    ///< 130 px
constexpr double kFuseLabelBottomFrac = 0.97; ///< 698 px
/// Two `fuse_label` detections within this many 720p pixels along y are the
/// same divider row.
constexpr int kFuseLabelDedupY720 = 35;
/// Cap successful formula/system fusions per shop visit.
constexpr int kMaxSystemFuseCrafts = 4;
/// Ticks to wait for the formula-fusion confirm/collect dialog after tapping
/// a recipe card above the dividing line.
constexpr int kSystemConfirmTimeout = 5;

enum class Stage {
    SkillReplace = 0,
    Heal,
    Sell,
    Buy,
    Fuse,
    Enhance,
    Leave,
};

const char* stageStateName(Stage stage) noexcept {
    switch (stage) {
        case Stage::SkillReplace: return kStateSkill;
        case Stage::Heal: return kStateHeal;
        case Stage::Sell: return kStateSell;
        case Stage::Buy: return kStateBuy;
        case Stage::Fuse: return kStateFuse;
        case Stage::Enhance: return kStateEnhance;
        case Stage::Leave: return kStateLeave;
    }
    return kStateLeave;
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::string joinPath(std::string dir, std::string_view leaf) {
    while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
    if (dir.empty()) return std::string(leaf);
    return dir + "/" + std::string(leaf);
}

std::string basenameOf(std::string_view path) {
    const std::size_t pos = path.find_last_of('/');
    return pos == std::string_view::npos ? std::string(path)
                                         : std::string(path.substr(pos + 1));
}

bool pathStartsWith(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool isDigit(char c) noexcept { return c >= '0' && c <= '9'; }

/// OCR digit normalisation, upstream `_MONEY_OCR_TRANSLATION`.
char normalizeMoneyDigit(char c) noexcept {
    switch (c) {
        case 'O': case 'o': case 'D': case 'Q': return '0';
        case 'I': case 'l': case '|': case '!': return '1';
        case 'Z': case 'z': return '2';
        case 's': case 'S': return '5';
        case 'G': return '6';
        case 'B': return '8';
        case 'h': return '4';
        default: break;
    }
    return c;
}

struct Mark {
    std::string id;
    int x = 0;
    int y = 0;
    int taps = 0;
};

/// A tile that must not be offered to generic fusion / selling.
struct ProtectedTile {
    int x = 0;
    int y = 0;
    /// Template correlation (0 = unknown). The own-archetype probe keeps its
    /// score so a discardable icon that explains the tile *better* still wins.
    float score = 0.0f;
    /// `rules.fusion_result` cards (and other unconditional guards) are
    /// protected regardless of any per-tile score.
    bool always = false;
};

bool nearMark(const std::vector<Mark>& marks, const std::string& id, int x, int y,
              int distance = 24) {
    for (const Mark& mark : marks) {
        if (mark.id != id) continue;
        if (std::abs(mark.x - x) <= distance && std::abs(mark.y - y) <= distance) {
            return true;
        }
    }
    return false;
}

bool overTapped(const std::vector<Mark>& marks, const std::string& id, int x, int y,
                int distance = 24, int limit = 1) {
    for (const Mark& mark : marks) {
        if (mark.id != id) continue;
        if (std::abs(mark.x - x) <= distance && std::abs(mark.y - y) <= distance) {
            return mark.taps >= limit;
        }
    }
    return false;
}

/// Position-only match. Upstream `processing_coordinates` de-duplicates a gift
/// list across categories within 40 px, so a tile matched by both a
/// `must_be_abandoned` crop and an `enhance_gifts/<system>` icon is tapped once.
bool nearAnyMark(const std::vector<Mark>& marks, int x, int y, int distance = 24) {
    for (const Mark& mark : marks) {
        if (std::abs(mark.x - x) <= distance && std::abs(mark.y - y) <= distance) {
            return true;
        }
    }
    return false;
}

void noteMark(std::vector<Mark>& marks, const std::string& id, int x, int y,
              int distance = 24) {
    for (Mark& mark : marks) {
        if (mark.id == id && std::abs(mark.x - x) <= distance &&
            std::abs(mark.y - y) <= distance) {
            ++mark.taps;
            mark.x = x;
            mark.y = y;
            return;
        }
    }
    marks.push_back(Mark{id, x, y, 1});
}

/// True when one of `tiles` protects `(x, y)` from a candidate match scoring
/// `score` (0 = unknown).
///
/// The own-archetype probe runs at 0.74, where the 20x21 grayscale gift icons
/// cross-match broadly; a bare position check therefore blanketed the whole
/// gift list and no discardable archetype gift was ever recognised (live
/// 5-floor run: `enhance_gifts/<discard>` never appeared, only
/// `must_be_abandoned`). Compare scores instead: a tile is protected only when
/// the own-archetype (or formula) template explains it at least as well as the
/// discardable candidate. A real own-archetype gift scores ~0.95-0.99 on its
/// own icon, while a genuine discardable gift at 0.80-0.84 beats the ~0.74-0.80
/// spurious own-template hit on its tile.
bool protectedByTile(const std::vector<ProtectedTile>& tiles, int x, int y,
                     float score, int radius) {
    for (const ProtectedTile& tile : tiles) {
        if (std::abs(tile.x - x) > radius || std::abs(tile.y - y) > radius) {
            continue;
        }
        if (tile.always) return true;
        // Unknown scores keep the conservative (protected) behaviour.
        if (tile.score <= 0.0f || score <= 0.0f) return true;
        if (tile.score >= score) return true;
    }
    return false;
}

int tapX(const AnchorMatch& m) noexcept {
    if (m.tap_x == 0 && m.tap_y == 0 && (m.match_x != 0 || m.match_y != 0)) {
        return m.match_x;
    }
    return m.tap_x;
}

int tapY(const AnchorMatch& m) noexcept {
    if (m.tap_x == 0 && m.tap_y == 0 && (m.match_x != 0 || m.match_y != 0)) {
        return m.match_y;
    }
    return m.tap_y;
}

/// Coin pick order for a 3-coin replacement panel (coins sorted by ascending
/// x). Mirror of upstream `in_shop.py:1196-1210`: `select_mode = 2 - mode`, so
/// mode 0 -> rightmost, 1 -> middle, 2 -> leftmost, and the "replace
/// everything" modes 3/4 walk `(1, 0)` / `(0, 1)`.
std::vector<int> skillModeSequence(int mode) {
    if (mode == 3) return {1, 0};
    if (mode == 4) return {0, 1};
    if (mode >= 0 && mode <= 2) return {2 - mode};
    return {};
}

/// Upstream `100 * scale` when `scale = frame.height / 1440`: the skill-replace
/// entry is clicked above the module crop (50 px at 720p).
int scaledUpstream(int pixels_at_1440, int frame_height) noexcept {
    return static_cast<int>(std::lround(
        static_cast<double>(pixels_at_1440) *
        static_cast<double>(frame_height > 0 ? frame_height : 720) / 1440.0));
}

bool fusionResultMatches(std::string_view path, int archetype) {
    const std::string base = basenameOf(path);
    const std::string arch(MirrorTeamConfig::archetypeName(archetype));
    if (base == arch) return true;
    return pathStartsWith(base, arch + "_");
}

}  // namespace

// ---------------------------------------------------------------------------
// ShopRules
// ---------------------------------------------------------------------------

ShopRules ShopRules::loadFromDir(const std::string& resource_dir) {
    ShopRules out;
    const std::string path = joinPath(resource_dir, "assets/rules.json");

    std::string error;
    const std::string text = jsonlite::readFile(path, &error);
    if (text.empty()) return out;

    const jsonlite::Value root = jsonlite::parse(text, &error);
    if (!root.isObject()) return out;

    const jsonlite::Value* shop = root.find("shop");
    if (shop == nullptr || !shop->isObject()) return out;

    const auto readList = [shop](const char* key, std::vector<std::string>& target) {
        const jsonlite::Value* array = shop->find(key);
        if (array == nullptr || !array->isArray()) return;
        for (std::size_t i = 0; i < array->size(); ++i) {
            const jsonlite::Value& item = array->at(i);
            if (!item.isString()) continue;
            std::string value(item.asString());
            if (!value.empty()) target.push_back(std::move(value));
        }
    };
    readList("must_purchase", out.must_purchase);
    readList("must_be_abandoned", out.must_be_abandoned);
    readList("fusion_result", out.fusion_result);
    out.loaded_from_file = true;
    return out;
}

// ---------------------------------------------------------------------------
// parseShopCostFromOcr
// ---------------------------------------------------------------------------

int parseShopCostFromOcr(std::string_view ocr_json) {
    if (ocr_json.empty()) return -1;

    std::string error;
    const jsonlite::Value root = jsonlite::parse(ocr_json, &error);
    if (!root.isObject()) return -1;

    const jsonlite::Value* lines = root.find("lines");
    if (lines == nullptr || !lines->isArray()) return -1;

    std::vector<std::string> texts;
    texts.reserve(lines->size());
    for (std::size_t i = 0; i < lines->size(); ++i) {
        const jsonlite::Value& line = lines->at(i);
        if (!line.isObject()) continue;
        const jsonlite::Value* text = line.find("text");
        if (text == nullptr || !text->isString()) continue;
        texts.emplace_back(text->asString());
    }
    if (texts.empty()) return -1;

    // Pass 1: already a clean number once spaces/commas are gone.
    for (const std::string& raw : texts) {
        std::string cleaned;
        for (char c : raw) {
            if (c == ' ' || c == ',' || c == '\t' || c == '\r' || c == '\n') continue;
            cleaned.push_back(c);
        }
        if (cleaned.empty() || cleaned.size() > 9) continue;
        bool all_digits = true;
        for (char c : cleaned) {
            if (!isDigit(c)) {
                all_digits = false;
                break;
            }
        }
        if (all_digits) return std::stoi(cleaned);
    }

    // Pass 2: OCR typos. Exact upstream order
    // `text.translate(_MONEY_OCR_TRANSLATION).isdigit()`: the substitution is
    // applied in place (each char maps to exactly one char, never dropped) and
    // the *whole* translated line must be digits. So `"3O5"` -> `305` and
    // `"l20"` -> `120`, while a word with one remappable letter (`"gift"`) is
    // rejected rather than silently coerced into a cost.
    for (const std::string& raw : texts) {
        std::string translated;
        translated.reserve(raw.size());
        for (char c : raw) {
            if (c == ' ' || c == ',' || c == '\t' || c == '\r' || c == '\n') continue;
            translated.push_back(normalizeMoneyDigit(c));
        }
        if (translated.empty() || translated.size() > 9) continue;
        bool all_digits = true;
        for (char c : translated) {
            if (!isDigit(c)) {
                all_digits = false;
                break;
            }
        }
        if (all_digits) return std::stoi(translated);
    }
    return -1;
}

// ---------------------------------------------------------------------------
// MirrorShopController::Impl
// ---------------------------------------------------------------------------

struct MirrorShopController::Impl {
    ShopRules rules;
    const ShopOcrSource* ocr_source = nullptr;

    Stage stage = Stage::SkillReplace;
    bool visit_active = false;

    // Per-step bindings (never retained across frames).
    FrameView frame;
    AnchorEngine* anchors = nullptr;
    const TaskAnchorSource* source = nullptr;
    OcrEngine* ocr = nullptr;
    const MirrorTeamConfig* team = nullptr;
    std::vector<std::string> locales = AnchorEngine::preferredLocales();

    // Latches.
    bool skill_done = false;
    bool heal_done = false;
    bool heal_tapped = false;
    bool sell_done = false;
    bool buy_done = false;
    bool fuse_done = false;
    bool enhance_done = false;

    // Skill replacement.
    int skill_slot = 0;
    int skill_mode_step = 0;
    int skill_coins_tapped = 0;  // bool as int to keep the latch obvious
    int skill_confirms = 0;
    int skill_entry_taps = 0;
    int skill_wait = 0;

    // Heal.
    int heal_wait = 0;

    // Sell.
    bool sell_mode_open = false;
    bool sell_dragged = false;
    bool sell_item_pending = false;
    int sell_pending_ticks = 0;
    std::vector<Mark> sell_marks;
    int sell_purchases = 0;

    // Buy.
    bool buy_pending = false;
    int purchase_taps = 0;
    int pending_wait = 0;
    int buy_taps = 0;
    int keyword_refreshes = 0;
    int normal_refreshes = 0;

    /// `in_shop.py:297-332` refresh dialog: refresh -> keyword_<archetype> ->
    /// confirm -> verify. `keyword_refreshes` only advances after the verify.
    enum class KeywordRefreshPhase {
        Idle = 0,
        PickKeyword,
        Confirm,
        Verify,
    };
    KeywordRefreshPhase keyword_phase = KeywordRefreshPhase::Idle;
    int keyword_pick_wait = 0;  ///< ticks spent waiting for the dialog
    int keyword_misses = 0;     ///< keyword crop misses in PickKeyword
    int keyword_cycles = 0;     ///< Verify -> PickKeyword retries (max 3)
    /// Set when a refresh dialog cannot be driven to a clean close. Until the
    /// visit ends the FSM never re-opens one (no infinite refresh loop).
    bool keyword_refresh_blocked = false;
    std::vector<Mark> buy_marks;
    /// Shelf tiles whose tap never produced `purchase_assets` (unaffordable /
    /// "Insufficient Cost"). Never re-tapped for the current shelf.
    std::vector<Mark> buy_failed;
    int shelf_buy_failures = 0;  ///< failed attempts on the current shelf
    bool buy_last_valid = false; ///< the last candidate tap (for failure marks)
    std::string buy_last_id;
    int buy_last_x = 0;
    int buy_last_y = 0;
    /// Last readable shop Cost (-1 = unreadable), diagnostics/tests.
    int last_shop_cost = -1;

    // Fuse.
    //
    // Upstream `in_shop.py:875-920` (`enter_fuse`) runs one loop that, in this
    // exact order, (1) clicks `keyword_<archetype>`, (2) clicks
    // `fuse_gift_confirm_assets` *only right after that keyword click*, (3)
    // clicks `fuse_to_select_keyword_assets` to open the picker and (4) clicks
    // `fuse_gift_assets` to enter the panel from the shop shelf.
    //
    // The confirm step is deliberately gated on a keyword tap: the ✓ button is
    // drawn (greyed) as soon as the keyword picker exists, so probing it first
    // used to skip keyword selection entirely, leave the fusion unset, and let
    // the cycle time out / auto-exit (bug #1).
    enum class FusePhase {
        Open = 0,
        Keyword,
        PickGifts,
        PressFuse,
        ConfirmFuse,  ///< post-fuse preview dialog (`enhance_and_fuse_and_sell_confirm_assets`)
        FuseSystem,   ///< `fuse_system_gifts`: craft formula/system gifts above the divider
        SystemConfirm, ///< confirm + collect a crafted formula gift
        ExitPanel,
    };
    FusePhase fuse_phase = FusePhase::Open;
    int fuse_cycles = 0;  ///< successful fusion cycles (max 3)
    int fuse_tries = 0;   ///< every cycle attempt, success or timeout (max 4)
    int fuse_picks = 0;
    /// True after we tapped `keyword_<archetype>` and are waiting for the ✓
    /// (`fuse_gift_confirm_assets`). The ✓ is only accepted while this is set.
    bool fuse_keyword_tapped = false;
    /// Keyword re-taps while the picker is open but the ✓ has not rendered.
    int fuse_keyword_taps = 0;
    /// True once `fusePanelOpen()` proved we really are inside the panel (not
    /// merely on the shop shelf). Also keeps the visit alive while a dialog
    /// hides every shop anchor.
    bool fuse_entered_panel = false;
    int fuse_open_taps = 0;
    int fuse_exit_taps = 0;
    int fuse_wait = 0;
    /// One downward drag per cycle (`in_shop.py:671-675`) to reveal gifts below
    /// the fold before giving up with fewer than three selectable tiles.
    bool fuse_scrolled = false;
    /// Persistent "the gift list was dragged down" latch so the system-fusion
    /// phase scrolls the list back to the top (`dy = -500 * scale`) before
    /// looking for the craftable formula section.
    bool fuse_list_scrolled_down = false;
    std::vector<Mark> fuse_marks;

    // System/formula fusion (`in_shop.py:683-782`, `fuse_system_gifts`).
    bool system_entered = false;
    bool system_done = false;
    int system_crafted = 0;
    int system_poll = 0;
    int system_confirm_taps = 0;
    std::string system_candidate_id;
    int system_candidate_x = 0;
    int system_candidate_y = 0;
    bool system_candidate_is_formula = false;
    /// Positions above the dividing line that failed to open a craftable dialog.
    std::vector<Mark> system_tried;

    // Enhance.
    bool enhance_panel_open = false;
    bool enhance_sort_done = false;
    bool enhance_sort_pending = false;
    int enhance_sort_x = 0;
    int enhance_sort_y = 0;
    bool enhance_gift_selected = false;
    bool enhance_await_confirm = false;
    bool enhance_closing = false;
    int enhance_close_taps = 0;
    int enhancements = 0;
    int enhance_stale = 0;
    int enhance_wait = 0;
    std::vector<std::pair<int, int>> enhanced_positions;

    // Leave.
    int leave_waits = 0;
    /// True once `leave_assets` was actually tapped. `leave_shop_confirm_assets`
    /// is a tiny generic checkmark that also matches the greyed-out fusion /
    /// enhance ✓, so it may only be accepted after the leave button.
    bool leave_clicked = false;

    // ---- matching -------------------------------------------------------

    void bind(const FrameView& in_frame, AnchorEngine& in_anchors,
              const TaskAnchorSource* in_source, OcrEngine* in_ocr) {
        frame = in_frame;
        anchors = &in_anchors;
        source = in_source;
        ocr = in_ocr;
    }

    bool find(const std::string& id, AnchorMatch* out = nullptr,
              float min_score = 0.0f) {
        AnchorMatch match;
        if (source != nullptr) {
            match = source->match(id);
        } else {
            match = anchors->matchBestVariant(frame, id, locales,
                                              SearchWindow::Normal, 0.0f, nullptr,
                                              0.90f);
        }
        bool found = match.matched && match.error.empty();
        if (found && min_score > 0.0f && match.score > 0.0f &&
            match.score < min_score) {
            found = false;
        }
        if (found && out != nullptr) *out = match;
        return found;
    }

    std::vector<AnchorMatch> findAll(const std::string& id,
                                     float min_score = 0.0f,
                                     float threshold_override = 0.0f) {
        std::vector<AnchorMatch> hits;
        if (source != nullptr) {
            hits = source->matchAll(id);
        } else {
            std::string error;
            hits = anchors->matchMultiTargets(frame, id, locales,
                                              threshold_override, 40, nullptr,
                                              &error);
        }
        if (min_score <= 0.0f) return hits;
        hits.erase(std::remove_if(hits.begin(), hits.end(),
                                  [min_score](const AnchorMatch& m) {
                                      return m.score > 0.0f && m.score < min_score;
                                  }),
                   hits.end());
        return hits;
    }

    /// True when a tap point belongs to the fusion panel's right-hand gift
    /// inventory. The left half of the panel is the fusion altar: a match there
    /// (a selected gift's icon is drawn again in the altar) must never be
    /// counted as a new pick. Base 1280x720 coordinates.
    bool inFusionGiftList(int x, int y) const {
        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const int left = static_cast<int>(std::lround(kFusionListLeftFrac * fw));
        const int right = static_cast<int>(std::lround(kFusionListRightFrac * fw));
        const int top = static_cast<int>(std::lround(kFusionListTopFrac * fh));
        const int bottom = static_cast<int>(std::lround(kFusionListBottomFrac * fh));
        return x >= left && x <= right && y >= top && y <= bottom;
    }

    /// True when a `mirror/shop/fuse_label` hit belongs to the right-hand
    /// fusion panel list. The dividers sit ~47 px left of column 1's centre
    /// (`in_shop.py:404`), so the left edge is relaxed to 0.45 * width while
    /// still excluding the shop shelf dividers on the far left.
    bool inFuseLabelRegion(int x, int y) const {
        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const int left = static_cast<int>(std::lround(kFuseLabelLeftFrac * fw));
        const int right = static_cast<int>(std::lround(kFuseLabelRightFrac * fw));
        const int top = static_cast<int>(std::lround(kFuseLabelTopFrac * fh));
        const int bottom =
            static_cast<int>(std::lround(kFuseLabelBottomFrac * fh));
        return x >= left && x <= right && y >= top && y <= bottom;
    }

    /// Distinct `fuse_label` divider rows in the right-hand list, sorted by
    /// `(y, x)`. Upstream `fuse_system_gifts` relies on at least two visible
    /// dividers (a craftable-formula section above the bottom one); duplicate
    /// detections of the same bar are merged within ~35 px along y at 720p.
    std::vector<std::pair<int, int>> fuseLabelPoints() {
        std::vector<std::pair<int, int>> hits;
        for (const AnchorMatch& m : findAll(kFuseLabel, 0.85f, 0.85f)) {
            const int x = tapX(m);
            const int y = tapY(m);
            if (!inFuseLabelRegion(x, y)) continue;
            hits.emplace_back(x, y);
        }
        std::sort(hits.begin(), hits.end(),
                  [](const std::pair<int, int>& a,
                     const std::pair<int, int>& b) {
                      if (a.second != b.second) return a.second < b.second;
                      return a.first < b.first;
                  });
        const int dedup =
            std::max(1, scaledUpstream(kFuseLabelDedupY720, frame.height));
        std::vector<std::pair<int, int>> unique;
        for (const auto& point : hits) {
            bool duplicate = false;
            for (const auto& kept : unique) {
                if (std::abs(point.second - kept.second) <= dedup) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) unique.push_back(point);
        }
        return unique;
    }

    /// Bottom-most visible divider row, or `nullopt` when fewer than two
    /// distinct `fuse_label` dividers are on screen (no craftable section).
    std::optional<int> fuseDividingLine() {
        const std::vector<std::pair<int, int>> points = fuseLabelPoints();
        if (points.size() < 2) return std::nullopt;
        return points.back().second;
    }

    /// Tiles that must never be offered to *generic* fusion:
    ///   * the team's own archetype icon (`enhance_gifts/<archetype>`), which
    ///     is upstream's `aggressive_save_systems` / `keep_archetype_gifts`
    ///     protection;
    ///   * every `fusion_result` gift of the active archetype — upstream only
    ///     feeds those to `fuse_system_gifts`, never to `fuse_useless_gifts`.
    ///
    /// Returned as position marks so a candidate whose tile merely *cross-
    /// matched* a discardable 20x21 archetype icon (the live `pierce`/`blunt`
    /// hits that were really Burn gifts) is rejected when the own-archetype icon
    /// matches the same tile.
    std::vector<ProtectedTile> protectedFusionTiles(int archetype) {
        std::vector<ProtectedTile> out;
        // Own-archetype gifts are never generic-fusion fodder: upstream
        // `Shop.__init__` keeps `self.system` out of `shop_sell_list` in every
        // strategy, and the live cross-match would otherwise burn Burn gifts as
        // fake `pierce`/`blunt` picks. This protection is unconditional — the
        // `keep_archetype_gifts` flag only governs *selling*.
        if (team != nullptr) {
            const std::string own = enhanceGiftId();
            // Probe slightly below 0.80 so own-archetype tiles are protected
            // even when a discardable icon cross-matches slightly higher. The
            // score is kept: `protectedByTile()` compares it against the
            // discardable candidate instead of blanketing a radius.
            for (const AnchorMatch& m : findAll(own, 0.74f, 0.74f)) {
                out.push_back(
                    ProtectedTile{tapX(m), tapY(m), m.score, false});
            }
        }
        for (const std::string& path : rules.fusion_result) {
            if (!fusionResultMatches(path, archetype)) continue;
            for (const AnchorMatch& m : findAll(path, 0.80f)) {
                out.push_back(ProtectedTile{tapX(m), tapY(m), 0.0f, true});
            }
        }
        return out;
    }

    /// True when the *shop screen itself* is on screen. Only distinctive shop
    /// UI may start a visit; see `kShopEntryAnchors`.
    bool shopVisible() {
        for (const char* id : kShopEntryAnchors) {
            if (find(id)) return true;
        }
        return false;
    }

    /// True when a shop modal is on screen. `shopVisible()` alone is not enough:
    /// a keyword-refresh/confirm or power-up dialog can cover `shop_coins_assets`
    /// and the shelf tabs, and `step()` must NOT treat that frame as "left the
    /// shop" (which would `resetAll()` and wipe the refresh sub-state).
    ///
    /// This only keeps an *already latched* visit alive (`step()` gates it on
    /// `visit_active`): the full-frame `keyword_<archetype>` crop and the 16x9
    /// `sort_button` are not probed because they false-match battle/loading art
    /// and used to start a bogus visit mid-combat (live 12-14 23:39-23:46).
    bool dialogVisible() {
        if (find(kRefreshKeywordConfirm)) return true;
        if (find(kPowerUp)) return true;
        if (find(kFuseToSelectKeyword)) return true;
        if (find(kFuseGiftConfirm)) return true;
        if (find(kFuseEgoGift)) return true;
        if (find(kFuseNinety)) return true;
        // Post-fuse preview dialog (`enhance_and_fuse_and_sell_confirm_assets`)
        // can cover `shop_coins_assets` and every shelf anchor.
        if (find(kSellConfirm)) return true;
        if (find(kSkillConfirm)) return true;
        return false;
    }

    /// Resolves the money OCR ROI from the manifest (`my_money_bbox` /
    /// `my_money_heal_bbox`, both authored at 1280x720) with the same
    /// hard-coded fallbacks `anchors.json` carries.
    bool moneyRoi(const char* bbox_id, int* rx, int* ry, int* rw, int* rh) {
        int x = 571;
        int y = 114;
        int w = 87;
        int h = 46;
        if (std::string_view(bbox_id) == kMyMoneyHealBBox) {
            x = 1116;
            y = 94;
            w = 80;
            h = 44;
        }
        const AnchorDef def = anchors->anchorById(bbox_id);
        if (def.valid()) {
            x = def.roi.x;
            y = def.roi.y;
            w = def.roi.width;
            h = def.roi.height;
        }
        if (w <= 0 || h <= 0) return false;
        *rx = x;
        *ry = y;
        *rw = w;
        *rh = h;
        return true;
    }

    int readMoney(const char* bbox_id) {
        if (ocr_source != nullptr) {
            return parseShopCostFromOcr(ocr_source->ocrJson(bbox_id));
        }
        if (ocr == nullptr || !ocr->available()) return -1;

        int rx = 0;
        int ry = 0;
        int rw = 0;
        int rh = 0;
        if (!moneyRoi(bbox_id, &rx, &ry, &rw, &rh)) return -1;
        return parseShopCostFromOcr(ocr->runOcr(frame, rx, ry, rw, rh));
    }

    /// Shop Cost with one upstream-style retry (`_get_cost` retries the crop at
    /// 2x when the first pass reads nothing). `OcrEngine::runOcr` already CLAHEs
    /// and 2x-upscales small ROIs, so the fallback widens the plate instead:
    /// some aspect ratios render the digits a couple of pixels outside the
    /// authored bbox. The result is cached for diagnostics.
    int readShopCost() {
        int cost = readMoney(kMyMoneyBBox);
        if (cost < 0 && ocr_source == nullptr && ocr != nullptr &&
            ocr->available()) {
            int rx = 0;
            int ry = 0;
            int rw = 0;
            int rh = 0;
            if (moneyRoi(kMyMoneyBBox, &rx, &ry, &rw, &rh)) {
                constexpr int kPadX = 6;
                constexpr int kPadY = 4;
                cost = parseShopCostFromOcr(
                    ocr->runOcr(frame, rx - kPadX, ry - kPadY,
                                rw + 2 * kPadX, rh + 2 * kPadY));
            }
        }
        last_shop_cost = cost;
        return cost;
    }

    /// Limbus paints an unaffordable gift's Cost label in red right below the
    /// tile. Mirrors upstream's colour-region primitives (`find_regions_by_color`)
    /// with thresholds tuned for the shop price plate. A frame without pixels
    /// (host tests, synthetic screens) never reports red.
    bool priceLooksUnaffordable(const AnchorMatch& gift) {
        if (frame.rgba_data == nullptr || frame.width <= 0 || frame.height <= 0) {
            return false;
        }
        const double scale =
            static_cast<double>(frame.height > 0 ? frame.height : 720) / 720.0;
        const int cx = tapX(gift);
        const int cy = tapY(gift);
        const int half = std::max(
            10, static_cast<int>(std::lround(32.0 * scale)));
        const int top =
            cy + static_cast<int>(std::lround(18.0 * scale));
        const int height =
            std::max(8, static_cast<int>(std::lround(40.0 * scale)));
        const int min_area = std::max(
            6, static_cast<int>(std::lround(12.0 * scale * scale)));
        const std::vector<ColorRegion> red = findRedRegions(
            frame, cx - half, top, half * 2, height,
            /*r_min=*/130, /*r_minus_gb_min=*/50, /*g_max=*/150,
            /*b_max=*/150, min_area, /*min_dist=*/4);
        return !red.empty();
    }

    // ---- action builders ------------------------------------------------

    ShopAction tap(const char* state, const std::string& anchor, int x, int y,
                   std::string message, int wait_ms = kTapWaitMs) const {
        ShopAction action;
        action.handled = true;
        action.state = state;
        action.action = "tap";
        action.anchor = anchor;
        action.x = x;
        action.y = y;
        action.wait_ms = wait_ms;
        action.message = std::move(message);
        return action;
    }

    ShopAction swipe(const char* state, const std::string& anchor, int x, int y,
                     int x2, int y2, int duration_ms, std::string message) const {
        ShopAction action;
        action.handled = true;
        action.state = state;
        action.action = "swipe";
        action.anchor = anchor;
        action.x = x;
        action.y = y;
        action.x2 = x2;
        action.y2 = y2;
        action.swipe_duration_ms = duration_ms;
        action.wait_ms = kWaitMs;
        action.message = std::move(message);
        return action;
    }

    ShopAction wait(const char* state, std::string message,
                    int wait_ms = kWaitMs) const {
        ShopAction action;
        action.handled = true;
        action.state = state;
        action.action = "wait";
        action.wait_ms = wait_ms;
        action.message = std::move(message);
        return action;
    }

    // ---- Skill replace --------------------------------------------------

    struct SkillSlot {
        std::string entry;
        std::string purchased;
    };

    std::vector<SkillSlot> skillSlots() {
        std::vector<SkillSlot> slots;
        if (find(kSuperShop)) {
            slots.push_back(SkillSlot{kSuperSkill1, kIdPurchased1});
            slots.push_back(SkillSlot{kSuperSkill2, kIdPurchased2});
            slots.push_back(SkillSlot{kIdSkillSearch, kIdPurchased0});
        } else {
            slots.push_back(SkillSlot{kSkillEntry, kIdPurchased0});
        }
        return slots;
    }

    void resetSkillStep() {
        skill_coins_tapped = 0;
        skill_confirms = 0;
        skill_entry_taps = 0;
        skill_wait = 0;
    }

    void advanceSkillStep(int mode) {
        const std::vector<int> sequence = skillModeSequence(mode);
        if (!sequence.empty() &&
            skill_mode_step + 1 < static_cast<int>(sequence.size())) {
            ++skill_mode_step;
        } else {
            ++skill_slot;
            skill_mode_step = 0;
        }
        resetSkillStep();
    }

    bool skillStepIsLast(int mode) const {
        const std::vector<int> sequence = skillModeSequence(mode);
        if (sequence.empty()) return true;
        return skill_mode_step + 1 >= static_cast<int>(sequence.size());
    }

    void skipSkillSlot() {
        ++skill_slot;
        skill_mode_step = 0;
        resetSkillStep();
    }

    std::optional<ShopAction> stepSkill(const MirrorTeamConfig& cfg) {
        if (skill_done) return std::nullopt;

        const std::vector<SkillSlot> slots = skillSlots();
        for (int guard = 0; guard < 16; ++guard) {
            // Skip already-replaced slots (`ID_skill_replace_N_purchased`).
            while (skill_slot < static_cast<int>(slots.size()) &&
                   find(slots[static_cast<std::size_t>(skill_slot)].purchased)) {
                ++skill_slot;
                skill_mode_step = 0;
                resetSkillStep();
            }
            if (skill_slot >= static_cast<int>(slots.size())) {
                skill_done = true;
                return std::nullopt;
            }

            const SkillSlot& slot = slots[static_cast<std::size_t>(skill_slot)];
            AnchorMatch confirm;
            const bool confirm_visible = find(kSkillConfirm, &confirm);
            AnchorMatch ret;
            const bool return_visible = find(kSkillReturn, &ret);

            if (skill_coins_tapped != 0) {
                if (confirm_visible && skill_confirms < 2) {
                    ++skill_confirms;
                    return tap(kStateSkill, kSkillConfirm, tapX(confirm),
                               tapY(confirm),
                               "confirm the shop skill replacement");
                }
                // The panel closed (success) or the retry budget is spent.
                if (return_visible) {
                    const bool was_last = skillStepIsLast(cfg.skill_replace_mode);
                    advanceSkillStep(cfg.skill_replace_mode);
                    if (!was_last) {
                        // A second pass of a "replace everything" mode only
                        // continues while the coin options are still on screen.
                        skipSkillSlot();
                    }
                    return tap(kStateSkill, kSkillReturn, tapX(ret), tapY(ret),
                               "leave the skill replacement search");
                }
                if (skill_confirms >= 2 && skill_wait < 2) {
                    // Grace tick: the search-return button renders one frame
                    // after the confirm dialog closes.
                    ++skill_wait;
                    return wait(kStateSkill,
                                "skill replacement: closing the confirm", 400);
                }
                const bool was_last = skillStepIsLast(cfg.skill_replace_mode);
                const bool more_coins = findAll(kSkillCoins).size() == 3;
                advanceSkillStep(cfg.skill_replace_mode);
                if (!was_last && !more_coins) {
                    // Nothing left to replace on this slot.
                    skipSkillSlot();
                }
                continue;
            }

            const std::vector<int> sequence =
                skillModeSequence(cfg.skill_replace_mode);
            if (sequence.empty()) {
                // Unknown mode: never guess a coin position.
                skipSkillSlot();
                continue;
            }

            std::vector<AnchorMatch> coins = findAll(kSkillCoins);
            if (coins.size() == 3) {
                std::sort(coins.begin(), coins.end(),
                          [](const AnchorMatch& a, const AnchorMatch& b) {
                              return tapX(a) < tapX(b);
                          });
                const std::size_t step = static_cast<std::size_t>(
                    std::min(skill_mode_step,
                             static_cast<int>(sequence.size()) - 1));
                const int index = sequence[step];
                const AnchorMatch& pick = coins[static_cast<std::size_t>(index)];
                skill_coins_tapped = 1;
                return tap(kStateSkill, kSkillCoins, tapX(pick), tapY(pick),
                           "select the skill replacement option");
            }

            if (confirm_visible) {
                // Panel is open but the coin strip has not been recognised yet.
                if (++skill_wait > 4) skipSkillSlot();
                return wait(kStateSkill, "skill replacement: reading options", 500);
            }

            AnchorMatch entry;
            if (skill_entry_taps < 2 && find(slot.entry, &entry)) {
                ++skill_entry_taps;
                skill_wait = 0;
                // Upstream `in_shop.py:1246` clicks `y - 100 * scale` above the
                // module crop (50 px at 720p), not the crop centre.
                const int offset = scaledUpstream(100, frame.height);
                return tap(kStateSkill, slot.entry, tapX(entry),
                           tapY(entry) - offset,
                           "open the skill replacement option");
            }
            // Two taps without the 3-coin strip or confirm: already handled.
            skipSkillSlot();
        }
        return wait(kStateSkill, "skill replacement: settling");
    }

    // ---- Heal -----------------------------------------------------------

    std::optional<ShopAction> stepHeal(const MirrorTeamConfig& cfg) {
        if (heal_done) return std::nullopt;

        if (heal_tapped) {
            AnchorMatch ret;
            if (find(kHealReturn, &ret)) {
                heal_done = true;
                return tap(kStateHeal, kHealReturn, tapX(ret), tapY(ret),
                           "return from the heal panel");
            }
            // The panel may close itself once everyone is healed.
            if (find(kShopCoins)) {
                heal_done = true;
                return std::nullopt;
            }
            if (++heal_wait > 6) {
                heal_done = true;
                return std::nullopt;
            }
            return wait(kStateHeal, "heal: waiting for the heal panel", 500);
        }

        // Cost gate: a readable price below 100 is not worth healing for.
        const int cost = readMoney(kMyMoneyHealBBox);
        if (cost >= 0 && cost < 100) {
            heal_done = true;
            return std::nullopt;
        }
        (void)cfg;

        AnchorMatch heal_all;
        if (find(kHealAll, &heal_all)) {
            heal_tapped = true;
            heal_wait = 0;
            return tap(kStateHeal, kHealAll, tapX(heal_all), tapY(heal_all),
                       "heal all sinners");
        }
        AnchorMatch entry;
        if (find(kHealEntry, &entry)) {
            heal_wait = 0;
            return tap(kStateHeal, kHealEntry, tapX(entry), tapY(entry),
                       "open the heal panel");
        }
        // No heal controls on this frame (already healed, or the panel never
        // appeared): do not tap the shared back button, just move on.
        heal_done = true;
        return std::nullopt;
    }

    // ---- Sell -----------------------------------------------------------

    std::optional<ShopAction> stepSell(const MirrorTeamConfig& cfg) {
        (void)cfg;
        if (sell_done) return std::nullopt;

        if (!sell_mode_open) {
            AnchorMatch tab;
            if (find(kSellGift, &tab)) {
                sell_mode_open = true;
                return tap(kStateSell, kSellGift, tapX(tab), tapY(tab),
                           "open the gift selling panel");
            }
            sell_done = true;
            return std::nullopt;
        }

        if (sell_purchases >= 10) {
            // Bounded: a visit sells at most 10 gifts (upstream `sell_chance`).
            if (++sell_pending_ticks > 2) {
                AnchorMatch ret;
                if (find(kReturn, &ret)) {
                    sell_done = true;
                    return tap(kStateSell, kReturn, tapX(ret), tapY(ret),
                               "leave the gift selling panel");
                }
                sell_done = true;
                return std::nullopt;
            }
            return wait(kStateSell, "sell: closing the selling panel", 400);
        }

        // A selected gift opens the sell-confirm control. Only tap it when a
        // gift selection is actually pending, never on a stale panel.
        if (sell_item_pending) {
            AnchorMatch confirm;
            if (find(kSellGiftConfirm, &confirm)) {
                ++sell_purchases;
                sell_item_pending = false;
                sell_pending_ticks = 0;
                return tap(kStateSell, kSellGiftConfirm, tapX(confirm),
                           tapY(confirm), "confirm selling the gift");
            }
            if (find(kSellConfirm, &confirm)) {
                ++sell_purchases;
                sell_item_pending = false;
                sell_pending_ticks = 0;
                return tap(kStateSell, kSellConfirm, tapX(confirm),
                           tapY(confirm), "confirm selling the gift");
            }
            if (++sell_pending_ticks > 2) {
                sell_item_pending = false;
                sell_pending_ticks = 0;
            } else {
                return wait(kStateSell, "sell: waiting for the sell confirm", 400);
            }
        }

        // Upstream `sell_gifts` (`in_shop.py:783-874`) sells every
        // `shop_sell_list` archetype first, through the 20x21 in-panel
        // `mirror/shop/enhance_gifts/<system>` icon at `find_element`'s default
        // 0.80 threshold. Walking only `rules.must_be_abandoned` ignored the
        // app's 弃置饰品体系 selection entirely, so those gifts were never
        // recognised or sold.
        bool has_discard_archetype = false;
        if (team != nullptr) {
            for (int discard : team->discard_gift_archetypes) {
                if (discard >= 0 && discard < 10 && discard != team->archetype) {
                    has_discard_archetype = true;
                    break;
                }
            }
        }
        if (has_discard_archetype && team != nullptr) {
            std::vector<ProtectedTile> protected_tiles;
            for (const AnchorMatch& m :
                 findAll(enhanceGiftId(), 0.74f, 0.74f)) {
                protected_tiles.push_back(
                    ProtectedTile{tapX(m), tapY(m), m.score, false});
            }
            // Own-archetype formula results are completed build pieces: never
            // sell them, even when a discardable template cross-matches.
            for (const std::string& path : rules.fusion_result) {
                if (!fusionResultMatches(path, team->archetype)) continue;
                for (const AnchorMatch& m : findAll(path, 0.80f)) {
                    protected_tiles.push_back(
                        ProtectedTile{tapX(m), tapY(m), 0.0f, true});
                }
            }
            // Both templates centre on the same 20x21 icon, so a tight radius
            // keeps adjacent inventory columns sellable.
            constexpr int kSellProtectRadius = 26;
            for (int discard : team->discard_gift_archetypes) {
                if (discard < 0 || discard >= 10 || discard == team->archetype) {
                    continue;
                }
                const std::string id =
                    "mirror/shop/enhance_gifts/" +
                    std::string(MirrorTeamConfig::archetypeName(discard));
                std::vector<AnchorMatch> hits = findAll(id, 0.80f);
                std::sort(hits.begin(), hits.end(),
                          [](const AnchorMatch& a, const AnchorMatch& b) {
                              const int a_row = tapY(a) / 40;
                              const int b_row = tapY(b) / 40;
                              if (a_row != b_row) return a_row < b_row;
                              return tapX(a) < tapX(b);
                          });
                for (const AnchorMatch& gift : hits) {
                    const int gx = tapX(gift);
                    const int gy = tapY(gift);
                    if (nearMark(sell_marks, id, gx, gy)) continue;
                    // Remember the position even when protected: an own
                    // archetype gift must never be re-evaluated every frame.
                    noteMark(sell_marks, id, gx, gy);
                    if (protectedByTile(protected_tiles, gx, gy, gift.score,
                                        kSellProtectRadius)) {
                        continue;
                    }
                    sell_item_pending = true;
                    sell_pending_ticks = 0;
                    return tap(kStateSell, id, gx, gy,
                               "select a discardable archetype gift to sell");
                }
            }
        }

        // Tap the discardable gifts in rules order. `sell_marks` de-dups each
        // position so an unconfirmed sell can never re-tap the same gift.
        for (const std::string& id : rules.must_be_abandoned) {
            if (keepsWhiteGossypium() &&
                id.find("white_gossypium") != std::string::npos) {
                continue;
            }
            AnchorMatch gift;
            if (!find(id, &gift)) continue;
            if (nearMark(sell_marks, id, tapX(gift), tapY(gift))) continue;
            noteMark(sell_marks, id, tapX(gift), tapY(gift));
            sell_item_pending = true;
            sell_pending_ticks = 0;
            return tap(kStateSell, id, tapX(gift), tapY(gift),
                       "select a discardable gift to sell");
        }

        // One downward drag per visit to reveal more gifts.
        if (!sell_dragged) {
            AnchorMatch block;
            if (find(kGiftsListBlock, &block)) {
                const int fh = frame.height > 0 ? frame.height : 720;
                const int dy = static_cast<int>(
                    std::lround(250.0 * static_cast<double>(fh) / 720.0));
                sell_dragged = true;
                return swipe(kStateSell, kGiftsListBlock, tapX(block), tapY(block),
                             tapX(block), tapY(block) + dy, kSwipeDurationMs,
                             "scroll the gift list");
            }
        }

        AnchorMatch ret;
        if (find(kReturn, &ret)) {
            sell_done = true;
            return tap(kStateSell, kReturn, tapX(ret), tapY(ret),
                       "finish selling gifts");
        }
        sell_done = true;
        return std::nullopt;
    }

    // ---- Buy ------------------------------------------------------------

    /// Marks the last candidate tap as a failed buy. It stays in `buy_failed`
    /// so the same shelf tile is never tapped again until the shelf is
    /// refreshed; two failures end buying on this shelf.
    void recordBuyFailure() {
        if (buy_last_valid) {
            noteMark(buy_failed, buy_last_id, buy_last_x, buy_last_y);
        }
        buy_last_valid = false;
        ++shelf_buy_failures;
    }

    /// Shared gate + tap builder for every shelf candidate. Returns false when
    /// the tile must be skipped (already tapped, known-failed, or red price).
    bool tryBuyCandidate(const std::string& id, const AnchorMatch& gift,
                         const char* message, std::optional<ShopAction>* out) {
        const int x = tapX(gift);
        const int y = tapY(gift);
        if (overTapped(buy_marks, id, x, y)) return false;
        if (nearMark(buy_failed, id, x, y)) return false;
        // Limbus renders an unaffordable Cost in red under the tile: never tap
        // it (the popup only costs a round trip through "Insufficient Cost").
        if (priceLooksUnaffordable(gift)) {
            noteMark(buy_failed, id, x, y);
            return false;
        }
        noteMark(buy_marks, id, x, y);
        buy_pending = true;
        purchase_taps = 0;
        pending_wait = 0;
        ++buy_taps;
        buy_last_valid = true;
        buy_last_id = id;
        buy_last_x = x;
        buy_last_y = y;
        *out = tap(kStateBuy, id, x, y, message);
        return true;
    }

    bool buyCandidate(std::optional<ShopAction>* out) {
        // Two unaffordable/failed taps already proved this shelf is out of
        // reach; keep the refresh decision to stepBuy().
        if (shelf_buy_failures >= kMaxShelfBuyFailures) return false;

        // (a) rules.must_purchase crops at 0.85.
        for (const std::string& id : rules.must_purchase) {
            AnchorMatch gift;
            if (!find(id, &gift, 0.85f)) continue;
            if (tryBuyCandidate(id, gift, "buy a must-purchase gift", out)) {
                return true;
            }
        }

        // (b) Aggressive fusion materials at 0.82.
        if (team != nullptr && team->shop_strategy == 2) {
            for (const char* id : {kLevelIVToBuy, kLevelIIIToBuy}) {
                AnchorMatch gift;
                if (!find(id, &gift, 0.82f)) continue;
                if (tryBuyCandidate(id, gift, "buy an enhancement material",
                                    out)) {
                    return true;
                }
            }
        }

        // (c) The team's own archetype gifts, row-major from the shelf.
        if (team != nullptr) {
            const std::string id =
                "mirror/shop/enhance_gifts/shop_" +
                std::string(MirrorTeamConfig::archetypeName(team->archetype));
            std::vector<AnchorMatch> hits = findAll(id, 0.85f);
            std::sort(hits.begin(), hits.end(),
                      [](const AnchorMatch& a, const AnchorMatch& b) {
                          const int a_row = tapY(a) / 40;
                          const int b_row = tapY(b) / 40;
                          if (a_row != b_row) return a_row < b_row;
                          return tapX(a) < tapX(b);
                      });
            for (const AnchorMatch& hit : hits) {
                if (tryBuyCandidate(id, hit, "buy an archetype gift", out)) {
                    return true;
                }
            }
        }
        return false;
    }

    /// `in_shop.py:297-332`: refresh -> select `keyword_<archetype>` -> confirm
    /// -> verify the confirm dialog actually closed. Returns `nullopt` only when
    /// the dialog is idle, so the shelf logic below can run.
    std::optional<ShopAction> stepKeywordRefresh() {
        if (keyword_phase == KeywordRefreshPhase::Idle) return std::nullopt;

        const int fw = frame.width > 0 ? frame.width : 1280;
        const int fh = frame.height > 0 ? frame.height : 720;
        const int blank_x = static_cast<int>(std::lround(fw * 0.05));
        const int blank_y = static_cast<int>(std::lround(fh * 0.05));

        if (keyword_phase == KeywordRefreshPhase::PickKeyword) {
            AnchorMatch keyword;
            if (find(keywordId(), &keyword)) {
                keyword_phase = KeywordRefreshPhase::Confirm;
                keyword_misses = 0;
                keyword_pick_wait = 0;
                return tap(kStateBuy, keywordId(), tapX(keyword), tapY(keyword),
                           "select the shop keyword to refresh");
            }
            AnchorMatch confirm;
            if (find(kRefreshKeywordConfirm, &confirm)) {
                // The dialog is up but the archetype label was not recognised.
                if (++keyword_misses >= 4) {
                    keyword_phase = KeywordRefreshPhase::Idle;
                    keyword_refresh_blocked = true;
                    keyword_misses = 0;
                    keyword_pick_wait = 0;
                    return tap(kStateBuy, std::string(), blank_x, blank_y,
                               "dismiss the unreadable keyword refresh dialog");
                }
                return wait(kStateBuy, "buy: reading the keyword choices", 500);
            }
            if (++keyword_pick_wait > 4) {
                // The refresh tap never produced a dialog. Stop trying for this
                // visit (and never burn the refresh budget).
                keyword_phase = KeywordRefreshPhase::Idle;
                keyword_refresh_blocked = true;
                keyword_pick_wait = 0;
                return wait(kStateBuy, "buy: keyword refresh did not open", 400);
            }
            return wait(kStateBuy, "buy: waiting for the keyword dialog", 400);
        }

        if (keyword_phase == KeywordRefreshPhase::Confirm) {
            AnchorMatch confirm;
            if (find(kRefreshKeywordConfirm, &confirm)) {
                keyword_phase = KeywordRefreshPhase::Verify;
                keyword_pick_wait = 0;
                return tap(kStateBuy, kRefreshKeywordConfirm, tapX(confirm),
                           tapY(confirm), "confirm the keyword refresh");
            }
            AnchorMatch keyword;
            if (find(keywordId(), &keyword)) {
                keyword_phase = KeywordRefreshPhase::PickKeyword;
                keyword_pick_wait = 0;
                return tap(kStateBuy, keywordId(), tapX(keyword), tapY(keyword),
                           "re-select the shop keyword");
            }
            // Dialog gone before the confirm tap: let Verify decide.
            keyword_phase = KeywordRefreshPhase::Verify;
            keyword_pick_wait = 0;
            return wait(kStateBuy, "buy: verifying the keyword refresh", 400);
        }

        // Verify: the confirm must disappear before the refresh counts.
        AnchorMatch confirm;
        if (find(kRefreshKeywordConfirm, &confirm)) {
            if (keyword_cycles < 3) {
                // Bounded upstream retry (keyword -> confirm) while it sticks.
                ++keyword_cycles;
                keyword_phase = KeywordRefreshPhase::PickKeyword;
                keyword_pick_wait = 0;
                keyword_misses = 0;
                return wait(kStateBuy, "buy: keyword refresh retry", 400);
            }
            keyword_phase = KeywordRefreshPhase::Idle;
            keyword_refresh_blocked = true;
            keyword_cycles = 0;
            keyword_misses = 0;
            return tap(kStateBuy, std::string(), blank_x, blank_y,
                       "dismiss the stuck keyword refresh dialog");
        }
        // Confirmed: only now spend one keyword-refresh budget unit.
        ++keyword_refreshes;
        keyword_phase = KeywordRefreshPhase::Idle;
        keyword_cycles = 0;
        keyword_misses = 0;
        keyword_pick_wait = 0;
        return wait(kStateBuy, "buy: keyword refresh applied", 300);
    }

    std::optional<ShopAction> stepBuy(const MirrorTeamConfig& cfg) {
        if (buy_done) return std::nullopt;

        // A keyword-refresh dialog owns the frame until it closes cleanly.
        if (auto action = stepKeywordRefresh()) return *action;

        // Pending purchase dialogs take priority over everything else.
        //
        // `ego_gift_get_confirm_assets` is shared by the successful "gift
        // acquired" plate and the "Insufficient Cost" popup (OK at 602,531).
        // When it appears before `purchase_assets` was ever tapped, the shelf
        // tap was rejected: remember that tile as unbuyable.
        AnchorMatch ego_confirm;
        if (find(kEgoGiftConfirm, &ego_confirm)) {
            if (buy_pending && purchase_taps == 0) recordBuyFailure();
            buy_pending = false;
            purchase_taps = 0;
            pending_wait = 0;
            return tap(kStateBuy, kEgoGiftConfirm, tapX(ego_confirm),
                       tapY(ego_confirm), "confirm the purchased gift");
        }
        AnchorMatch purchase;
        if (find(kPurchase, &purchase) && buy_pending) {
            if (purchase_taps < 1) {
                ++purchase_taps;
                ++buy_taps;
                return tap(kStateBuy, kPurchase, tapX(purchase), tapY(purchase),
                           "press purchase");
            }
            // Already pressed purchase once: the dialog is merely lingering.
            // Do not mark the tile as unbuyable in that case.
            buy_pending = false;
            purchase_taps = 0;
        }

        if (buy_taps >= 30) {
            buy_done = true;
            return std::nullopt;
        }

        // Nothing on the shelf: settle the pending selection (if any) first.
        if (buy_pending) {
            if (++pending_wait > 3) {
                // No purchase dialog after a shelf tap: unaffordable tile. If
                // purchase was already pressed, the buy succeeded — never mark
                // it as failed just because the ego plate is slow.
                if (purchase_taps == 0) recordBuyFailure();
                buy_pending = false;
                pending_wait = 0;
            } else {
                return wait(kStateBuy, "buy: waiting for the purchase dialog",
                            500);
            }
        }

        const int cost = readShopCost();

        // Upstream `buy_gifts` stops shopping once the wallet is below the
        // refresh thresholds; below the cheapest gift there is nothing left to
        // buy either, so skip both the shelf walk and the refresh budget.
        if (cost >= 0 && cost < kMinGiftCost) {
            buy_done = true;
            return wait(kStateBuy,
                        "buy: cost " + std::to_string(cost) +
                            " below the " + std::to_string(kMinGiftCost) +
                            " gift floor; skipping purchases and refreshes",
                        300);
        }

        std::optional<ShopAction> action;
        if (buyCandidate(&action)) return *action;

        // Keyword refresh first (300+), then the normal refresh (200+).
        if (!keyword_refresh_blocked &&
            keyword_refreshes < cfg.max_keyword_refresh &&
            (cost < 0 || cost >= 300)) {
            AnchorMatch refresh;
            if (find(kRefreshKeyword, &refresh)) {
                // Enter the dialog FSM; the budget is only spent after Verify.
                keyword_phase = KeywordRefreshPhase::PickKeyword;
                keyword_pick_wait = 0;
                keyword_misses = 0;
                keyword_cycles = 0;
                return tap(kStateBuy, kRefreshKeyword, tapX(refresh),
                           tapY(refresh), "refresh the shop keywords");
            }
        }
        if (normal_refreshes < cfg.max_normal_refresh &&
            (cost < 0 || cost >= 200)) {
            AnchorMatch refresh;
            if (find(kRefresh, &refresh)) {
                ++normal_refreshes;
                // A normal refresh replaces the shelf: drop the per-shelf
                // tap/failure history so the new stock can be bought.
                buy_marks.clear();
                buy_failed.clear();
                shelf_buy_failures = 0;
                buy_last_valid = false;
                return tap(kStateBuy, kRefresh, tapX(refresh), tapY(refresh),
                           "refresh the shop");
            }
        }

        buy_done = true;
        return std::nullopt;
    }

    // ---- Fuse -----------------------------------------------------------

    std::string keywordId() const {
        const int archetype = team != nullptr ? team->archetype : 0;
        return "mirror/shop/keyword/keyword_" +
               std::string(MirrorTeamConfig::archetypeName(archetype));
    }

    std::string enhanceGiftId() const {
        const int archetype = team != nullptr ? team->archetype : 0;
        return "mirror/shop/enhance_gifts/" +
               std::string(MirrorTeamConfig::archetypeName(archetype));
    }

    /// Upstream `sell_gifts` / `fuse_useless_gifts` skip the white-gossypium
    /// (bleed) gift while "bleed" is in `shop_sell_list`, i.e. while the team
    /// is discarding bleed gifts (the team's own system never enters that
    /// list, so the own-archetype check is part of the same condition).
    bool keepsWhiteGossypium() const {
        if (team == nullptr || team->archetype == 1) return false;
        return std::find(team->discard_gift_archetypes.begin(),
                         team->discard_gift_archetypes.end(),
                         1) != team->discard_gift_archetypes.end();
    }

    /// Genuine in-panel anchors only. `kFuseLabel` is deliberately excluded: it
    /// is a 14x44 full-frame crop that also matches the shop shelf's vertical
    /// dividers, which previously made the FSM believe the panel was open and
    /// skip `FusePhase::Open` entirely.
    bool fusePanelOpen() {
        // `kSellConfirm` is the post-fuse preview ✓; keeping it here makes a
        // timed-out cycle dismiss the dialog instead of leaving it on screen.
        return find(kFuseToSelectKeyword) || find(kFuseGiftConfirm) ||
               find(kFuseNinety) || find(kFuseEgoGift) ||
               find(kSellConfirm);
    }

    /// Taps one gift inside the open fusion panel: the archetype's formula
    /// results first, then discardables. `findAll` mirrors upstream's
    /// `image_with_multiple_targets` (`in_shop.py:564-582`): three copies of the
    /// *same* gift must all be selectable, which a single-best `find` could not
    /// do (it re-tapped one tile and the cycle timed out). Never `fuse_label` —
    /// it matches the shelf's vertical dividers, not a gift row.
    std::optional<ShopAction> fusePickAction() {
        const int archetype = team != nullptr ? team->archetype : 0;
        // Computed once per frame: own-archetype / formula-result tiles that a
        // discardable template may have cross-matched (grayscale 20x21 icons at
        // 0.80 easily match across archetypes).
        const std::vector<ProtectedTile> protected_tiles =
            protectedFusionTiles(archetype);
        // When the Fusion panel shows the craftable-formula section (>= 2
        // distinct `fuse_label` dividers), generic discardable fusion may only
        // pick tiles below the bottom divider (`in_shop.py:713`).
        const std::optional<int> dividing_line = fuseDividingLine();

        // Tile pitch is ~95 px at 720p; a 72x74 `fusion_result` center sits
        // ~35 px from its 20x21 corner badge, so protect within half a tile
        // (52 px at 720p) without touching adjacent tiles.
        const int protect_radius = scaledUpstream(104, frame.height);

        const auto pickFrom = [this, &protected_tiles, protect_radius,
                               &dividing_line](const std::string& id,
                                               std::string message,
                                               float min_score)
            -> std::optional<ShopAction> {
            std::vector<AnchorMatch> hits = findAll(id, min_score);
            // Upstream `processing_coordinates` sorts top-to-bottom, then
            // left-to-right (a 40 px row bucket at 720p) and de-duplicates
            // positions across categories.
            std::sort(hits.begin(), hits.end(),
                      [](const AnchorMatch& a, const AnchorMatch& b) {
                          const int a_row = tapY(a) / 40;
                          const int b_row = tapY(b) / 40;
                          if (a_row != b_row) return a_row < b_row;
                          return tapX(a) < tapX(b);
                      });
            for (const AnchorMatch& gift : hits) {
                const int gx = tapX(gift);
                const int gy = tapY(gift);
                // Right-hand inventory only: never the left fusion altar.
                if (!inFusionGiftList(gx, gy)) continue;
                // Never feed the top craftable-formula section to generic
                // discardable fusion.
                if (dividing_line && gy <= *dividing_line) continue;
                if (nearAnyMark(fuse_marks, gx, gy)) continue;
                // Never generic-fuse a tile where the active archetype's icon
                // (or one of its formula results) explains the tile at least as
                // well as this discardable candidate.
                if (protectedByTile(protected_tiles, gx, gy, gift.score,
                                    protect_radius)) {
                    continue;
                }
                noteMark(fuse_marks, id, gx, gy);
                ++fuse_picks;
                return tap(kStateFuse, id, gx, gy, std::move(message));
            }
            return std::nullopt;
        };

        // `in_shop.py:563-584` (`fuse_useless_gifts`): the discardable gift
        // list is built from `must_be_abandoned` AND every `shop_sell_list`
        // archetype's in-panel gift icon
        // (`mirror/shop/enhance_gifts/<system>`, 20x21 — *not* the 14x18
        // `shop_<system>` shelf badge). Missing the second category is why the
        // live run only saw one selectable gift while the player owned several.
        for (const std::string& id : rules.must_be_abandoned) {
            // Upstream `fuse_useless_gifts` (`in_shop.py:560-562`) keeps the
            // white-gossypium (bleed) gift when bleed gifts are being discarded.
            if (keepsWhiteGossypium() &&
                id.find("white_gossypium") != std::string::npos) {
                continue;
            }
            if (auto action =
                    pickFrom(id, "pick a discardable gift for fusion", 0.80f)) {
                return action;
            }
        }
        if (team != nullptr) {
            for (int discard : team->discard_gift_archetypes) {
                if (discard < 0 || discard >= 10) continue;
                // Upstream `Shop.__init__` (`in_shop.py:21-26`) never puts the
                // team's own system in `shop_sell_list`, in *any* mode. Feeding
                // own-archetype gifts to generic fusion burns the team's build
                // (live bug #2). `must_be_abandoned` above stays mode-agnostic.
                if (discard == archetype) continue;
                const std::string id =
                    "mirror/shop/enhance_gifts/" +
                    std::string(MirrorTeamConfig::archetypeName(discard));
                // Upstream `find_element(..., find_type="image_with_multiple_
                // targets")` uses its default 0.80 threshold for the 20x21
                // `enhance_gifts/<system>` badge. 0.85 rejected every genuine
                // discardable gift in the live 5-floor run; own-archetype (and
                // formula) protection is enforced by `protectedByTile()` via
                // the per-tile score comparison instead.
                if (auto action = pickFrom(
                        id, "pick a discardable archetype gift for fusion",
                        0.80f)) {
                    return action;
                }
            }
        }
        // `rules.fusion_result` is deliberately NOT tapped here: upstream only
        // uses those 72x74 crafted-result icons in `fuse_system_gifts`
        // (`in_shop.py:683-745`), never as generic `fuse_useless_gifts` fodder.
        // Feeding them to generic fusion can consume the team's own completed
        // formula gifts (live bug #2).
        return std::nullopt;
    }

    /// A cycle ends either in a collected gift (`success`) or in a timeout.
    /// `fuse_tries` bounds *every* attempt; `fuse_cycles` counts successes only,
    /// so a broken frame can never make a stalled panel look productive.
    ///
    /// Generic discardable fusion is only phase 1 of upstream `fuse_gift`
    /// (`in_shop.py:929-960`): once no more useless gifts can be fused, the
    /// system/formula phase (`fuse_system_gifts`) runs in the same panel before
    /// it may be closed.
    void completeFuseCycle(bool success) {
        ++fuse_tries;
        if (success) ++fuse_cycles;
        fuse_picks = 0;
        fuse_keyword_tapped = false;
        fuse_keyword_taps = 0;
        fuse_wait = 0;
        fuse_scrolled = false;
        fuse_marks.clear();
        const bool useless_exhausted = fuse_cycles >= 3 || fuse_tries >= 4;
        if (useless_exhausted || !success) {
            if (system_done) {
                fuse_done = true;
                return;
            }
            fuse_phase = FusePhase::FuseSystem;
            system_poll = 0;
            system_confirm_taps = 0;
            return;
        }
        // Back to the open panel so the next cycle re-opens the fuse tab.
        fuse_phase = FusePhase::Open;
    }

    /// System/formula fusion is finished: close the panel only after both
    /// generic and system fusion have completed.
    void finishSystemFusion() {
        system_done = true;
        system_poll = 0;
        system_confirm_taps = 0;
        system_tried.clear();
        if (fusePanelOpen()) {
            fuse_phase = FusePhase::ExitPanel;
            fuse_exit_taps = 0;
        } else {
            fuse_done = true;
        }
    }

    std::optional<ShopAction> stepFuse(const MirrorTeamConfig& cfg) {
        (void)cfg;
        if (fuse_done) return std::nullopt;

        for (int guard = 0; guard < 12; ++guard) {
            if (fuse_done) return std::nullopt;
            switch (fuse_phase) {
                case FusePhase::Open: {
                    if (fusePanelOpen()) {
                        fuse_entered_panel = true;
                        fuse_phase = FusePhase::Keyword;
                        fuse_wait = 0;
                        continue;
                    }
                    AnchorMatch open;
                    if (fuse_open_taps < 4 && find(kFuseGift, &open)) {
                        ++fuse_open_taps;
                        fuse_wait = 0;
                        return tap(kStateFuse, kFuseGift, tapX(open), tapY(open),
                                   "open the gift fusion panel");
                    }
                    if (++fuse_wait > 4) {
                        // The fusion tab never opened: do not stall the visit.
                        fuse_done = true;
                        return std::nullopt;
                    }
                    return wait(kStateFuse, "fuse: waiting for the fusion tab");
                }
                case FusePhase::Keyword: {
                    // Upstream `enter_fuse` only clicks
                    // `fuse_gift_confirm_assets` *immediately after* clicking
                    // `keyword_<archetype>`. The ✓ is painted (greyed) the
                    // moment the picker exists, so it must never be accepted
                    // before a keyword tap — that skipped keyword selection and
                    // stalled/auto-exited the fusion (bug #1).
                    if (fuse_keyword_tapped) {
                        AnchorMatch confirm;
                        if (find(kFuseGiftConfirm, &confirm)) {
                            fuse_keyword_tapped = false;
                            fuse_phase = FusePhase::PickGifts;
                            fuse_wait = 0;
                            return tap(kStateFuse, kFuseGiftConfirm,
                                       tapX(confirm), tapY(confirm),
                                       "confirm the fusion keyword");
                        }
                        // Give the ✓ a couple of frames to render before
                        // re-selecting the archetype.
                        if (++fuse_wait >= 2) {
                            AnchorMatch keyword;
                            const bool keyword_visible =
                                fuse_keyword_taps < 3 &&
                                find(keywordId(), &keyword);
                            if (keyword_visible) {
                                ++fuse_keyword_taps;
                                fuse_wait = 0;
                                return tap(kStateFuse, keywordId(),
                                           tapX(keyword), tapY(keyword),
                                           "select the fusion keyword");
                            }
                            // The picker closed without its ✓: if the panel
                            // body is back, continue with gift selection.
                            if (find(kFuseEgoGift) || find(kFuseNinety)) {
                                fuse_phase = FusePhase::PickGifts;
                                fuse_wait = 0;
                                continue;
                            }
                        }
                        if (fuse_wait > 8) {
                            fuse_phase = FusePhase::ExitPanel;
                            fuse_exit_taps = 0;
                            fuse_wait = 0;
                            continue;
                        }
                        return wait(kStateFuse,
                                    "fuse: waiting for the keyword confirm", 400);
                    }

                    // 1) A visible archetype keyword means the picker is open.
                    AnchorMatch keyword;
                    if (find(keywordId(), &keyword)) {
                        ++fuse_keyword_taps;
                        fuse_keyword_tapped = true;
                        fuse_wait = 0;
                        return tap(kStateFuse, keywordId(), tapX(keyword),
                                   tapY(keyword), "select the fusion keyword");
                    }
                    // 2) The fusion screen's empty keyword slot opens the
                    //    picker (`enter_fuse` step 3). Priority over the ✓.
                    AnchorMatch select;
                    if (find(kFuseToSelectKeyword, &select)) {
                        fuse_wait = 0;
                        return tap(kStateFuse, kFuseToSelectKeyword,
                                   tapX(select), tapY(select),
                                   "open the keyword selector");
                    }
                    // 3) Panel body with no picker rendered: the keyword is
                    //    already set (later cycle) — go select gifts.
                    if (find(kFuseEgoGift) || find(kFuseNinety)) {
                        fuse_phase = FusePhase::PickGifts;
                        fuse_wait = 0;
                        continue;
                    }
                    if (++fuse_wait > 6) {
                        // The keyword control never rendered: leave the panel
                        // (ExitPanel keeps its own bound, no stuck visit).
                        fuse_phase = FusePhase::ExitPanel;
                        fuse_exit_taps = 0;
                        fuse_wait = 0;
                        continue;
                    }
                    return wait(kStateFuse, "fuse: waiting for the keyword panel");
                }
                case FusePhase::PickGifts: {
                    AnchorMatch ego_confirm;
                    if (find(kEgoGiftConfirm, &ego_confirm)) {
                        completeFuseCycle(true);
                        return tap(kStateFuse, kEgoGiftConfirm, tapX(ego_confirm),
                                   tapY(ego_confirm), "confirm the fused gift");
                    }
                    AnchorMatch ninety;
                    const bool ninety_visible = find(kFuseNinety, &ninety);
                    // Upstream's normal path selects three gifts first.
                    if (ninety_visible && fuse_picks >= kUpstreamFusePicks) {
                        fuse_phase = FusePhase::PressFuse;
                        fuse_wait = 0;
                        continue;
                    }
                    if (fuse_picks < kUpstreamFusePicks) {
                        if (auto action = fusePickAction()) {
                            fuse_wait = 0;
                            return *action;
                        }
                        // No more selectable tile is visible. A visible 90 %
                        // plate is only trusted once at least two *genuine*
                        // gifts are selected (the game fuses from two up), so
                        // never press Fuse with 0-1 real picks (live bug #1).
                        if (ninety_visible && fuse_picks >= kMinFusePicks) {
                            fuse_phase = FusePhase::PressFuse;
                            fuse_wait = 0;
                            continue;
                        }
                        // Upstream (`in_shop.py:669-675`) drags the gift list
                        // down once to reveal more tiles before it concludes
                        // that fewer than three gifts are selectable. Only
                        // scroll *before* the first pick: after a selection the
                        // tiles shift and re-tapping a still-visible selected
                        // gift would deselect it in-game (live bug).
                        if (!fuse_scrolled && fuse_picks == 0) {
                            AnchorMatch block;
                            if (find(kGiftsListBlock, &block)) {
                                fuse_scrolled = true;
                                fuse_list_scrolled_down = true;
                                fuse_wait = 0;
                                // Drag the scrollbar handle DOWN (`y -> y+dy`),
                                // exactly like upstream `mouse_drag(..., dy=500)`
                                // at `in_shop.py:674`; the list scrolls toward
                                // its lower rows.
                                return swipe(
                                    kStateFuse, kGiftsListBlock, tapX(block),
                                    tapY(block), tapX(block),
                                    tapY(block) +
                                        scaledUpstream(500, frame.height),
                                    kSwipeDurationMs,
                                    "scroll the fusion gift list");
                            }
                        }
                        // Upstream `fuse_useless_gifts` returns when fewer than
                        // three gifts can be selected (`len(my_list) <= 2`).
                        // Never press Fuse below upstream's minimum: exit the
                        // panel cleanly instead (bug #1).
                        if (++fuse_wait > 2) {
                            completeFuseCycle(false);
                            continue;
                        }
                        return wait(kStateFuse,
                                    "fuse: waiting for selectable gifts", 400);
                    }
                    fuse_phase = FusePhase::PressFuse;
                    fuse_wait = 0;
                    continue;
                }
                case FusePhase::PressFuse: {
                    // Hard safety gate: the Fuse button may only be pressed
                    // after at least two genuinely selected gifts (the game's
                    // own minimum). With 0-1 picks the panel is left without
                    // pressing anything.
                    if (fuse_picks < kMinFusePicks) {
                        fuse_phase = FusePhase::ExitPanel;
                        fuse_exit_taps = 0;
                        fuse_wait = 0;
                        continue;
                    }
                    AnchorMatch fuse_button;
                    if (find(kFuseEgoGift, &fuse_button)) {
                        fuse_phase = FusePhase::ConfirmFuse;
                        fuse_wait = 0;
                        return tap(kStateFuse, kFuseEgoGift, tapX(fuse_button),
                                   tapY(fuse_button), "fuse the gifts");
                    }
                    AnchorMatch ego_confirm;
                    if (find(kEgoGiftConfirm, &ego_confirm)) {
                        completeFuseCycle(true);
                        return tap(kStateFuse, kEgoGiftConfirm, tapX(ego_confirm),
                                   tapY(ego_confirm), "confirm the fused gift");
                    }
                    if (++fuse_wait > 8) {
                        completeFuseCycle(false);
                        continue;
                    }
                    return wait(kStateFuse, "fuse: waiting for the fuse button");
                }
                case FusePhase::ConfirmFuse: {
                    // Upstream `fuse_useless_gifts` (`in_shop.py:626-651`) and
                    // `fuse_system_gifts` (`767-777`) confirm the post-fuse
                    // preview with `enhance_and_fuse_and_sell_confirm_assets`,
                    // then collect with `ego_gift_get_confirm_assets` — NOT the
                    // keyword picker's `fuse_gift_confirm_assets`.
                    AnchorMatch ego_confirm;
                    if (find(kEgoGiftConfirm, &ego_confirm)) {
                        completeFuseCycle(true);
                        return tap(kStateFuse, kEgoGiftConfirm, tapX(ego_confirm),
                                   tapY(ego_confirm), "collect the fused gift");
                    }
                    AnchorMatch confirm;
                    if (find(kSellConfirm, &confirm) && fuse_wait < 2) {
                        ++fuse_wait;
                        return tap(kStateFuse, kSellConfirm, tapX(confirm),
                                   tapY(confirm), "confirm the fusion");
                    }
                    if (++fuse_wait > 5) {
                        // If we already confirmed the fusion and the outer
                        // `MIRROR_ACQUIRE_GIFT` rung collected the result,
                        // `ego_gift_get_confirm` will not reappear here.
                        completeFuseCycle(/*success=*/true);
                        continue;
                    }
                    return wait(kStateFuse, "fuse: waiting for the fusion confirm");
                }
                case FusePhase::FuseSystem: {
                    // Upstream `fuse_system_gifts` (`in_shop.py:683-782`).
                    if (!system_entered) {
                        system_entered = true;
                        system_tried.clear();
                        system_poll = 0;
                        system_confirm_taps = 0;
                    }
                    if (system_crafted >= kMaxSystemFuseCrafts) {
                        finishSystemFusion();
                        continue;
                    }
                    // (a) Scroll the gift list back to the top so the craftable
                    // formula section (above the bottom divider) is visible.
                    if (fuse_list_scrolled_down) {
                        AnchorMatch block;
                        if (find(kGiftsListBlock, &block)) {
                            fuse_list_scrolled_down = false;
                            return swipe(
                                kStateFuse, kGiftsListBlock, tapX(block),
                                tapY(block), tapX(block),
                                tapY(block) -
                                    scaledUpstream(500, frame.height),
                                kSwipeDurationMs,
                                "scroll the fusion gift list to the top");
                        }
                        fuse_list_scrolled_down = false;
                    }
                    // (b) >= 2 distinct divider rows are required; otherwise
                    // there is no craftable formula section on screen.
                    const std::vector<std::pair<int, int>> labels =
                        fuseLabelPoints();
                    if (labels.size() < 2) {
                        finishSystemFusion();
                        continue;
                    }
                    const int dividing_line = labels.back().second;
                    const int archetype =
                        team != nullptr ? team->archetype : 0;
                    const int dedup_radius = 24;

                    bool tapped = false;
                    bool is_formula = false;
                    std::string candidate_id;
                    int candidate_x = 0;
                    int candidate_y = 0;

                    // Priority 1: own-archetype `rules.fusion_result` cards
                    // strictly above the bottom divider.
                    for (const std::string& path : rules.fusion_result) {
                        if (!fusionResultMatches(path, archetype)) continue;
                        std::vector<AnchorMatch> hits = findAll(path, 0.80f);
                        std::sort(hits.begin(), hits.end(),
                                  [](const AnchorMatch& a,
                                     const AnchorMatch& b) {
                                      if (tapY(a) != tapY(b)) {
                                          return tapY(a) < tapY(b);
                                      }
                                      return tapX(a) < tapX(b);
                                  });
                        for (const AnchorMatch& hit : hits) {
                            const int hx = tapX(hit);
                            const int hy = tapY(hit);
                            if (!inFusionGiftList(hx, hy)) continue;
                            if (hy >= dividing_line) continue;
                            if (nearAnyMark(system_tried, hx, hy,
                                            dedup_radius)) {
                                continue;
                            }
                            candidate_id = path;
                            candidate_x = hx;
                            candidate_y = hy;
                            tapped = true;
                            is_formula = true;
                            break;
                        }
                        if (tapped) break;
                    }

                    // Priority 2: fallback own-archetype gift icons above the
                    // divider when no formula-result sprite matched.
                    if (!tapped) {
                        std::vector<AnchorMatch> hits =
                            findAll(enhanceGiftId(), 0.80f);
                        std::sort(hits.begin(), hits.end(),
                                  [](const AnchorMatch& a,
                                     const AnchorMatch& b) {
                                      if (tapY(a) != tapY(b)) {
                                          return tapY(a) < tapY(b);
                                      }
                                      return tapX(a) < tapX(b);
                                  });
                        std::vector<std::pair<int, int>> accepted;
                        for (const AnchorMatch& hit : hits) {
                            const int hx = tapX(hit);
                            const int hy = tapY(hit);
                            if (!inFusionGiftList(hx, hy)) continue;
                            if (hy >= dividing_line) continue;
                            if (nearAnyMark(system_tried, hx, hy,
                                            dedup_radius)) {
                                continue;
                            }
                            bool duplicate = false;
                            for (const auto& kept : accepted) {
                                if (std::abs(hx - kept.first) <= dedup_radius &&
                                    std::abs(hy - kept.second) <=
                                        dedup_radius) {
                                    duplicate = true;
                                    break;
                                }
                            }
                            if (duplicate) continue;
                            accepted.emplace_back(hx, hy);
                            candidate_id = enhanceGiftId();
                            candidate_x = hx;
                            candidate_y = hy;
                            tapped = true;
                            is_formula = false;
                            break;
                        }
                    }

                    if (!tapped) {
                        finishSystemFusion();
                        continue;
                    }

                    system_candidate_id = candidate_id;
                    system_candidate_x = candidate_x;
                    system_candidate_y = candidate_y;
                    system_candidate_is_formula = is_formula;
                    system_poll = 0;
                    system_confirm_taps = 0;
                    fuse_phase = FusePhase::SystemConfirm;
                    return tap(kStateFuse, candidate_id, candidate_x,
                               candidate_y,
                               is_formula ? "craft a formula gift above the divider"
                                          : "craft a system gift above the divider");
                }
                case FusePhase::SystemConfirm: {
                    // After tapping a recipe card above the divider the game
                    // opens the preview confirm directly; no gift picking and
                    // no `fuse_ego_gift_assets` tap.
                    AnchorMatch ego_confirm;
                    if (find(kEgoGiftConfirm, &ego_confirm)) {
                        ++system_crafted;
                        system_tried.clear();
                        system_poll = 0;
                        system_confirm_taps = 0;
                        fuse_phase = FusePhase::FuseSystem;
                        return tap(kStateFuse, kEgoGiftConfirm,
                                   tapX(ego_confirm), tapY(ego_confirm),
                                   system_candidate_is_formula
                                       ? "collect the crafted formula gift"
                                       : "collect the crafted system gift");
                    }
                    if (++system_poll > kSystemConfirmTimeout) {
                        // The tapped card was not actually craftable (e.g. a
                        // fallback icon above the divider): skip that position
                        // and try the next candidate above the divider.
                        noteMark(system_tried, system_candidate_id,
                                 system_candidate_x, system_candidate_y, 24);
                        system_poll = 0;
                        system_confirm_taps = 0;
                        fuse_phase = FusePhase::FuseSystem;
                        continue;
                    }
                    AnchorMatch confirm;
                    if (system_confirm_taps < 2 &&
                        find(kSellConfirm, &confirm)) {
                        ++system_confirm_taps;
                        return tap(kStateFuse, kSellConfirm, tapX(confirm),
                                   tapY(confirm),
                                   "confirm the formula fusion");
                    }
                    return wait(kStateFuse,
                                "fuse: waiting for the formula fusion confirm",
                                400);
                }
                case FusePhase::ExitPanel: {
                    if (!fusePanelOpen()) {
                        fuse_done = true;
                        return std::nullopt;
                    }
                    if (fuse_exit_taps >= kFuseExitMaxTaps) {
                        // Bounded: even if the panel refuses to close, hand the
                        // frame back so Leave can retry the close path.
                        fuse_done = true;
                        return std::nullopt;
                    }
                    // A real post-fuse result plate is the only thing the ✓
                    // (`ego_gift_get_confirm_assets`) may dismiss here.
                    // `enhance_and_fuse_and_sell_confirm_assets` is the panel's
                    // own greyed-out confirm: tapping it NEVER closes Fusion
                    // (live bug: three taps, panel stayed open).
                    AnchorMatch ego_confirm;
                    if (find(kEgoGiftConfirm, &ego_confirm)) {
                        ++fuse_exit_taps;
                        return tap(kStateFuse, kEgoGiftConfirm,
                                   tapX(ego_confirm), tapY(ego_confirm),
                                   "dismiss the fused gift result");
                    }
                    // Upstream closes the panel with
                    // `mouse_click_blank(times=3)` + `return_assets`
                    // (`in_shop.py:677`, `1349-1351`). The bottom-right return
                    // button is the in-panel close; the blank corner is the
                    // fallback when it is not rendered.
                    AnchorMatch ret;
                    if (find(kReturn, &ret)) {
                        ++fuse_exit_taps;
                        return tap(kStateFuse, kReturn, tapX(ret), tapY(ret),
                                   "leave the fusion panel");
                    }
                    ++fuse_exit_taps;
                    const int fw = frame.width > 0 ? frame.width : 1280;
                    const int fh = frame.height > 0 ? frame.height : 720;
                    return tap(kStateFuse, std::string(),
                               static_cast<int>(std::lround(fw * 0.05)),
                               static_cast<int>(std::lround(fh * 0.05)),
                               "dismiss the fusion panel");
                }
            }
        }
        return wait(kStateFuse, "fuse: settling");
    }

    // ---- Enhance --------------------------------------------------------

    bool isEnhanced(int x, int y) const {
        for (const auto& position : enhanced_positions) {
            if (std::abs(position.first - x) <= 24 &&
                std::abs(position.second - y) <= 24) {
                return true;
            }
        }
        return false;
    }

    std::optional<ShopAction> stepEnhance(const MirrorTeamConfig& cfg) {
        (void)cfg;
        if (enhance_done) return std::nullopt;

        // `power_up_confirm` is only meaningful right after `power_up_assets`
        // was tapped; probing it unconditionally tapped stale dialogs.
        if (enhance_await_confirm) {
            AnchorMatch confirm;
            if (find(kPowerUpConfirm, &confirm)) {
                ++enhancements;
                enhance_await_confirm = false;
                enhance_wait = 0;
                if (enhancements >= 4) enhance_closing = true;
                return tap(kStateEnhance, kPowerUpConfirm, tapX(confirm),
                           tapY(confirm), "confirm the gift power-up");
            }
            if (++enhance_wait > 3) {
                enhance_await_confirm = false;
                enhance_wait = 0;
            } else {
                return wait(kStateEnhance,
                            "enhance: waiting for the power-up confirm", 400);
            }
        }

        if (!enhance_panel_open) {
            AnchorMatch entry;
            if (find(kEnhanceEntry, &entry)) {
                enhance_panel_open = true;
                enhance_wait = 0;
                return tap(kStateEnhance, kEnhanceEntry, tapX(entry), tapY(entry),
                           "open the gift enhancement panel");
            }
            if (++enhance_wait > 10) {
                enhance_done = true;
                return std::nullopt;
            }
            return wait(kStateEnhance,
                        "enhance: waiting for the enhancement tab");
        }

        // Closing (`in_shop.py:1050-1060` + `mouse_click_blank`): once the
        // budget is spent (or nothing is left to enhance), leave the panel
        // before advancing to Leave. NEVER skip the close tap just because
        // `power_up_assets` is greyed out (unaffordable/max-tier gift selected):
        // live phone left the Enhance panel open and starved `stepLeave()`.
        if (enhance_closing || enhancements >= 4 || enhance_stale >= 2) {
            enhance_closing = true;
            AnchorMatch ret;
            if (find(kReturn, &ret)) {
                ++enhance_close_taps;
                if (enhance_close_taps >= 2) enhance_done = true;
                return tap(kStateEnhance, kReturn, tapX(ret), tapY(ret),
                           "close the enhancement panel");
            }
            // If `leave_assets` is already visible (and no return button), the
            // Enhance panel is already closed and we are back on the main shop.
            if (find(kLeave)) {
                enhance_done = true;
                return std::nullopt;
            }
            if (enhance_close_taps < 2) {
                ++enhance_close_taps;
                if (enhance_close_taps >= 2) enhance_done = true;
                const int fw = frame.width > 0 ? frame.width : 1280;
                const int fh = frame.height > 0 ? frame.height : 720;
                return tap(kStateEnhance, std::string(),
                           static_cast<int>(std::lround(fw * 0.05)),
                           static_cast<int>(std::lround(fh * 0.05)),
                           "dismiss the enhancement panel");
            }
            enhance_done = true;
            return std::nullopt;
        }

        // Optional level sort, once: sort button then the `+200*scale` row.
        if (!enhance_sort_done) {
            enhance_sort_done = true;
            AnchorMatch sort;
            if (find(kSortButton, &sort)) {
                enhance_sort_x = tapX(sort);
                enhance_sort_y = tapY(sort);
                enhance_sort_pending = true;
                return tap(kStateEnhance, kSortButton, enhance_sort_x,
                           enhance_sort_y, "sort the enhancement gift list");
            }
        }
        if (enhance_sort_pending) {
            enhance_sort_pending = false;
            return tap(kStateEnhance, kSortButton, enhance_sort_x,
                       enhance_sort_y + scaledUpstream(200, frame.height),
                       "select the level sort row");
        }

        if (!enhance_gift_selected) {
            const int fw = frame.width > 0 ? frame.width : 1280;
            const int fh = frame.height > 0 ? frame.height : 720;
            const int left = static_cast<int>(std::lround(0.5151 * fw));
            const int top = static_cast<int>(std::lround(0.3380 * fh));
            const int right = static_cast<int>(std::lround(0.8844 * fw));
            // Live Enhance gifts sit at y ≈ 0.80-0.88 * height (≈ 570-630 at
            // 720p). The upstream 0.7130 cut-off hid the whole live grid.
            const int bottom = static_cast<int>(std::lround(0.88 * fh));

            std::vector<AnchorMatch> usable;
            for (const AnchorMatch& gift : findAll(enhanceGiftId())) {
                const int x = tapX(gift);
                const int y = tapY(gift);
                if (x < left || x > right || y < top || y > bottom) continue;
                if (isEnhanced(x, y)) continue;
                usable.push_back(gift);
            }
            std::sort(usable.begin(), usable.end(),
                      [](const AnchorMatch& a, const AnchorMatch& b) {
                          if (tapY(a) != tapY(b)) return tapY(a) < tapY(b);
                          return tapX(a) < tapX(b);
                      });
            if (!usable.empty()) {
                const AnchorMatch& gift = usable.front();
                enhanced_positions.emplace_back(tapX(gift), tapY(gift));
                enhance_gift_selected = true;
                enhance_stale = 0;
                enhance_wait = 0;
                return tap(kStateEnhance, enhanceGiftId(), tapX(gift),
                           tapY(gift), "select a gift to enhance");
            }

            if (++enhance_stale >= 2) {
                enhance_closing = true;
                return wait(kStateEnhance,
                            "enhance: no more gifts to enhance", 300);
            }
            return wait(kStateEnhance,
                        "enhance: no more gifts in the scan region");
        }

        // A gift is selected: power it up, then (only then) the confirm.
        AnchorMatch power;
        if (find(kPowerUp, &power)) {
            enhance_gift_selected = false;
            enhance_await_confirm = true;
            enhance_wait = 0;
            return tap(kStateEnhance, kPowerUp, tapX(power), tapY(power),
                       "power up the selected gift");
        }
        if (++enhance_wait > 3) {
            enhance_gift_selected = false;
            enhance_wait = 0;
            if (++enhance_stale >= 2) enhance_closing = true;
            return wait(kStateEnhance, "enhance: power-up did not open", 300);
        }
        return wait(kStateEnhance, "enhance: waiting for the power-up button",
                    400);
    }

    // ---- Leave ----------------------------------------------------------

    /// Returns `nullopt` when the leave control never appears: the visit is
    /// reset and control goes back to `runMirror()`'s recovery ladder instead
    /// of spinning here forever.
    std::optional<ShopAction> stepLeave() {
        // `leave_shop_confirm_assets` is a 26x18 checkmark that also matches the
        // greyed-in ✓ of an open Fusion / Enhance panel. Live bug: with the
        // fusion panel still open, Leave tapped that confirm forever without
        // ever pressing `leave_assets`. Only accept it after the leave button
        // was actually tapped, and prefer it while the confirmation is up.
        if (leave_clicked) {
            AnchorMatch confirm;
            if (find(kLeaveConfirm, &confirm)) {
                leave_waits = 0;
                return tap(kStateLeave, kLeaveConfirm, tapX(confirm),
                           tapY(confirm), "confirm leaving the mirror shop");
            }
        }

        AnchorMatch leave;
        if (find(kLeave, &leave)) {
            leave_waits = 0;
            leave_clicked = true;
            return tap(kStateLeave, kLeave, tapX(leave), tapY(leave),
                       "leave the mirror shop");
        }

        // No leave control yet and no leave tap either: a sub-panel is still
        // covering the bottom-right corner. Close it with the shop return
        // button (heal's return is the same control on the heal page) instead
        // of counting straight toward the recovery ladder.
        if (!leave_clicked) {
            AnchorMatch ret;
            if (find(kReturn, &ret)) {
                leave_waits = 0;
                return tap(kStateLeave, kReturn, tapX(ret), tapY(ret),
                           "close the open shop panel before leaving");
            }
            if (find(kHealReturn, &ret)) {
                leave_waits = 0;
                return tap(kStateLeave, kHealReturn, tapX(ret), tapY(ret),
                           "close the heal panel before leaving");
            }
            // Enhance and modal popups have no `return_assets` button —
            // upstream dismisses them by clicking a blank corner outside the
            // modal (`mouse_click_blank`). Try up to 3 blank taps when a shop
            // sub-panel was opened or is visibly covering `leave_assets`.
            if ((enhance_panel_open || dialogVisible()) &&
                (leave_waits == 2 || leave_waits == 5 || leave_waits == 8)) {
                ++leave_waits;
                const int fw = frame.width > 0 ? frame.width : 1280;
                const int fh = frame.height > 0 ? frame.height : 720;
                return tap(kStateLeave, std::string(),
                           static_cast<int>(std::lround(fw * 0.05)),
                           static_cast<int>(std::lround(fh * 0.05)),
                           "dismiss lingering shop panel before leaving");
            }
        }

        if (++leave_waits > 15) {
            resetAll();
            return std::nullopt;
        }
        return wait(kStateLeave, "mirror shop: waiting for the leave button");
    }

    void resetAll() {
        stage = Stage::SkillReplace;
        visit_active = false;
        skill_done = false;
        heal_done = false;
        heal_tapped = false;
        sell_done = false;
        buy_done = false;
        fuse_done = false;
        enhance_done = false;

        skill_slot = 0;
        skill_mode_step = 0;
        skill_coins_tapped = 0;
        skill_confirms = 0;
        skill_entry_taps = 0;
        skill_wait = 0;

        heal_wait = 0;

        sell_mode_open = false;
        sell_dragged = false;
        sell_item_pending = false;
        sell_pending_ticks = 0;
        sell_purchases = 0;
        sell_marks.clear();

        buy_pending = false;
        purchase_taps = 0;
        pending_wait = 0;
        buy_taps = 0;
        keyword_refreshes = 0;
        normal_refreshes = 0;
        keyword_phase = KeywordRefreshPhase::Idle;
        keyword_pick_wait = 0;
        keyword_misses = 0;
        keyword_cycles = 0;
        keyword_refresh_blocked = false;
        buy_marks.clear();
        buy_failed.clear();
        shelf_buy_failures = 0;
        buy_last_valid = false;
        buy_last_id.clear();
        buy_last_x = 0;
        buy_last_y = 0;
        last_shop_cost = -1;

        fuse_phase = FusePhase::Open;
        fuse_cycles = 0;
        fuse_tries = 0;
        fuse_picks = 0;
        fuse_keyword_tapped = false;
        fuse_keyword_taps = 0;
        fuse_entered_panel = false;
        fuse_open_taps = 0;
        fuse_exit_taps = 0;
        fuse_wait = 0;
        fuse_scrolled = false;
        fuse_list_scrolled_down = false;
        fuse_marks.clear();

        system_entered = false;
        system_done = false;
        system_crafted = 0;
        system_poll = 0;
        system_confirm_taps = 0;
        system_candidate_id.clear();
        system_candidate_x = 0;
        system_candidate_y = 0;
        system_candidate_is_formula = false;
        system_tried.clear();

        enhance_panel_open = false;
        enhance_sort_done = false;
        enhance_sort_pending = false;
        enhance_sort_x = 0;
        enhance_sort_y = 0;
        enhance_gift_selected = false;
        enhance_await_confirm = false;
        enhance_closing = false;
        enhance_close_taps = 0;
        enhancements = 0;
        enhance_stale = 0;
        enhance_wait = 0;
        enhanced_positions.clear();

        leave_waits = 0;
        leave_clicked = false;
    }
};

// ---------------------------------------------------------------------------
// MirrorShopController
// ---------------------------------------------------------------------------

MirrorShopController::MirrorShopController() : impl_(std::make_unique<Impl>()) {}
MirrorShopController::~MirrorShopController() = default;

void MirrorShopController::resetVisit() { impl_->resetAll(); }

void MirrorShopController::loadRules(const std::string& resource_dir) {
    impl_->rules = ShopRules::loadFromDir(resource_dir);
}

const ShopRules& MirrorShopController::rules() const noexcept {
    return impl_->rules;
}

void MirrorShopController::setOcrSource(const ShopOcrSource* source) noexcept {
    impl_->ocr_source = source;
}

bool MirrorShopController::visitActive() const noexcept {
    return impl_->visit_active;
}

std::string MirrorShopController::stageName() const {
    return stageStateName(impl_->stage);
}

int MirrorShopController::lastShopCost() const noexcept {
    return impl_->last_shop_cost;
}

bool MirrorShopController::dialogVisible() const {
    if (impl_->source == nullptr && impl_->anchors == nullptr) return false;
    return impl_->dialogVisible();
}

bool MirrorShopController::dialogVisible(
    const FrameView& frame, const MirrorTeamConfig& team, AnchorEngine& anchors,
    const TaskAnchorSource* override_source) const {
    impl_->bind(frame, anchors, override_source, impl_->ocr);
    impl_->team = &team;
    return impl_->dialogVisible();
}

ShopAction MirrorShopController::step(const FrameView& frame,
                                      const MirrorTeamConfig& team, int floor,
                                      AnchorEngine& anchors,
                                      const TaskAnchorSource* override_source,
                                      OcrEngine* ocr) {
    Impl& d = *impl_;
    d.bind(frame, anchors, override_source, ocr);
    d.team = &team;

    // A shop modal (keyword refresh / power-up / fusion panels) may cover
    // `shop_coins_assets` and every panel anchor. Treating that as "left the
    // shop" used to `resetAll()` mid-dialog and wipe the refresh sub-state.
    //
    // The fusion keyword picker / post-fuse overlay can hide every anchor the
    // detector knows (the active archetype's crop included). Once the panel was
    // proven open, a fusion cycle owns the frame until it ends, so a single
    // unmatched frame must not wipe the visit ("卡住然后自动退出").
    const bool fuse_owns_frame =
        d.stage == Stage::Fuse && d.fuse_entered_panel && !d.fuse_done;
    // A modal may keep an OPEN visit alive, but it may never start one: the
    // dialog anchors are small generics that also match battle/loading art.
    // Requiring a distinctive shelf/panel anchor here stops the bogus
    // `MIRROR_SHOP_BUY` / `MIRROR_SHOP_FUSE` visits the live phone latched
    // between combat frames.
    const bool shop_screen = d.shopVisible();
    const bool keeps_open_visit = d.visit_active && d.dialogVisible();
    if (!shop_screen && !keeps_open_visit && !fuse_owns_frame) {
        d.resetAll();
        ShopAction action;
        action.handled = false;
        action.state = stageStateName(d.stage);
        action.action = "wait";
        action.wait_ms = kWaitMs;
        action.message = "not on a mirror shop screen";
        return action;
    }
    d.visit_active = true;

    // `ignore_shop[floor - 1]`: straight to Leave, every other stage skipped.
    if (floor >= 1 && floor <= 5 &&
        team.ignore_shop[static_cast<std::size_t>(floor - 1)]) {
        d.stage = Stage::Leave;
    }

    for (int guard = 0; guard < 16; ++guard) {
        switch (d.stage) {
            case Stage::SkillReplace: {
                if (!team.skill_replace_enabled) {
                    d.stage = Stage::Heal;
                    continue;
                }
                if (auto action = d.stepSkill(team)) return *action;
                d.stage = Stage::Heal;
                continue;
            }
            case Stage::Heal: {
                if (!team.shop_heal) {
                    d.stage = Stage::Sell;
                    continue;
                }
                if (auto action = d.stepHeal(team)) return *action;
                d.stage = Stage::Sell;
                continue;
            }
            case Stage::Sell: {
                if (!team.shop_sell || team.shop_strategy != 0) {
                    d.stage = Stage::Buy;
                    continue;
                }
                if (auto action = d.stepSell(team)) return *action;
                d.stage = Stage::Buy;
                continue;
            }
            case Stage::Buy: {
                if (!team.shop_buy) {
                    d.stage = Stage::Fuse;
                    continue;
                }
                if (auto action = d.stepBuy(team)) return *action;
                d.stage = Stage::Fuse;
                continue;
            }
            case Stage::Fuse: {
                if (!team.shop_fuse || team.shop_strategy < 1) {
                    d.stage = Stage::Enhance;
                    continue;
                }
                if (auto action = d.stepFuse(team)) return *action;
                d.stage = Stage::Enhance;
                continue;
            }
            case Stage::Enhance: {
                const bool aggressive_only =
                    team.shop_strategy == 2 && team.aggressive_fusion_only;
                if (!team.shop_enhance || aggressive_only) {
                    d.stage = Stage::Leave;
                    continue;
                }
                if (auto action = d.stepEnhance(team)) return *action;
                d.stage = Stage::Leave;
                continue;
            }
            case Stage::Leave: {
                if (auto action = d.stepLeave()) return *action;
                ShopAction action;
                action.handled = false;
                action.state = kStateLeave;
                action.action = "wait";
                action.wait_ms = kWaitMs;
                action.message =
                    "mirror shop: leave control missing; visit reset";
                return action;
            }
        }
    }
    return d.wait(stageStateName(d.stage), "mirror shop: stage loop guard");
}
}  // namespace aalc
