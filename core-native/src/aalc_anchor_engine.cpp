// AALC-Android — AALC anchor-driven engine (see aalc_anchor_engine.hpp).

#include "aalc/aalc_anchor_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "aalc/json_lite.hpp"

#ifdef AALC_WITH_OPENCV
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#endif

namespace aalc {
namespace {

constexpr int kDefaultBaseWidth = 1280;
constexpr int kDefaultBaseHeight = 720;
constexpr int kClamPaddingPx = 30;
constexpr int kNormalPaddingPx = 100;

const char* const kKnownIds[] = {
    "home/window_assets",
    "home/drive_assets",
    "home/mail_assets",
    "home/enkephalin_box_assets",
    "home/luxcavation_assets",
    "home/season_assets",
    "home/mirror_dungeons_assets",
    "enkephalin/all_in_assets",
    "enkephalin/enkephalin_confirm_assets",
    "enkephalin/enkephalin_cancel_assets",
    "enkephalin/use_lunacy_assets",
    "teams/identify_assets",
    "battle/win_rate_assets",
    "battle/pause_assets",
    "battle/normal_to_battle_assets",
    "battle/battle_finish_confirm_assets",
    "base/connecting_assets",
    "base/retry",
    "base/update_close_assets",
    "base/renew_confirm_assets",
};

const char* const kKnownLocales[] = {"en", "share", "zh_cn"};

/// Locale sweep order for every task/step query. `share` first: it holds the
/// language-neutral art, `en`/`zh_cn` only override text-bearing controls.
const char* const kPreferenceLocales[] = {"share", "en", "zh_cn"};


// Global guard anchors (recoverable dialogs that can appear at any time).
constexpr const char* kGuardConnecting = "base/connecting_assets";
constexpr const char* kGuardRetry = "base/retry";
/// Same reconnect dialog as `base/retry` under upstream's other name; treated
/// with the same strict `0.90` threshold (upstream `retry.py:237/239`).
constexpr const char* kGuardTryAgain = "base/try_again";
constexpr const char* kGuardUpdateClose = "base/update_close_assets";
constexpr const char* kGuardRenewConfirm = "base/renew_confirm_assets";

// Enkephalin flow anchors.
constexpr const char* kEnkephalinBox = "home/enkephalin_box_assets";
constexpr const char* kPanelAllIn = "enkephalin/all_in_assets";
constexpr const char* kPanelConfirm = "enkephalin/enkephalin_confirm_assets";
constexpr const char* kPanelCancel = "enkephalin/enkephalin_cancel_assets";
constexpr const char* kPanelUseLunacy = "enkephalin/use_lunacy_assets";


#ifdef AALC_WITH_OPENCV
constexpr bool kNativeMatching = true;
#else
constexpr bool kNativeMatching = false;
#endif

constexpr int kDailyStepLobby = 0;
constexpr int kDailyStepPanel = 1;
constexpr int kDailyStepDone = 2;

/// Step index for one decision state (kept for backward-compatible JSON).
int dailyStepIndex(const std::string& state) {
    if (state == "DONE") return kDailyStepDone;
    if (state == "PANEL") return kDailyStepPanel;
    return kDailyStepLobby;
}

const char* windowName(SearchWindow window) {
    switch (window) {
        case SearchWindow::Clam: return "clam";
        case SearchWindow::Normal: return "normal";
        case SearchWindow::Aggressive: return "aggressive";
    }
    return "normal";
}

const char* dailyStepName(int step) {
    switch (step) {
        case kDailyStepLobby: return "LOBBY";
        case kDailyStepPanel: return "PANEL";
        default: return "DONE";
    }
}

/// Theme rank for variant ordering: `default` (0) before `dark` (1) before
/// anything else (2). `anchors.json` is sorted alphabetically, so manifest
/// order alone puts `dark` first - which is exactly the bug that made
/// `all_in` / `confirm` / `cancel` fail and the lobby button get re-tapped.
int themeRank(const std::string& theme) {
    if (theme == "default") return 0;
    if (theme == "dark") return 1;
    return 2;
}

std::string jsonIntArray(const std::vector<int>& values) {
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) out += ",";
        out += std::to_string(values[i]);
    }
    out += "]";
    return out;
}

std::string jsonPoint(int x, int y) { return jsonIntArray({x, y}); }

std::string jsonRect(const Rect& r) {
    return jsonIntArray({r.x, r.y, r.width, r.height});
}

#ifdef AALC_WITH_OPENCV
[[nodiscard]] int clampInt(int value, int lo, int hi) {
    return value < lo ? lo : (value > hi ? hi : value);
}
#endif

[[nodiscard]] double elapsedMs(
    const std::chrono::steady_clock::time_point& begin) {
    const auto end = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

/// Absolute sprite path for one manifest entry. `sprite` is stored relative to
/// the asset root (`<resourceDir>/assets`).
[[nodiscard]] std::string resolveSpritePath(const std::string& resource_dir,
                                            const std::string& sprite) {
    if (sprite.empty()) return {};
    if (sprite.front() == '/') return sprite;  // already absolute
    if (resource_dir.empty()) return sprite;
    std::string base = resource_dir;
    if (!base.empty() && base.back() == '/') base.pop_back();
    return base + "/assets/" + sprite;
}

}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------

struct AnchorEngine::Impl {
    std::string resource_dir;
    AnchorManifestInfo info;
    bool manifest_loaded = false;
    /// Post-tap settle gate shared by the daily step (and mirrored by the task
    /// runner). `dry_run` still holds it so the planned cadence matches live.
    TapGate tap_gate{kDefaultTapCooldownMs};
    std::function<int64_t()> clock;
    EnkephalinStateMachine enkephalin;
    std::mutex mutex;

    [[nodiscard]] int64_t nowMs() const { return clock ? clock() : steadyNowMs(); }

#ifdef AALC_WITH_OPENCV
    struct SpriteEntry {
        cv::Mat image;      ///< grayscale, already resized to the manifest size
        float stddev = 0.0f;///< flat (featureless) sprites are rejected
        bool loadable = false;
        std::string error;
    };

    std::unordered_map<std::string, SpriteEntry> sprites;

    cv::Mat frame_gray;
    int cached_width = 0;
    int cached_height = 0;
    int64_t cached_ts = -1;

    /// Decodes (and memoises) one sprite. Returns nullptr when it cannot be read.
    const SpriteEntry* spriteFor(const AnchorDef& anchor, std::string* error) {
        auto it = sprites.find(anchor.sprite_path);
        if (it != sprites.end()) {
            if (!it->second.loadable) {
                if (error != nullptr) *error = it->second.error;
                return nullptr;
            }
            return &it->second;
        }

        SpriteEntry entry;
        entry.image = cv::imread(anchor.sprite_path, cv::IMREAD_GRAYSCALE);
        if (entry.image.empty()) {
            entry.loadable = false;
            entry.error = "cannot decode sprite: " + anchor.sprite_path;
            if (error != nullptr) *error = entry.error;
            sprites.emplace(anchor.sprite_path, std::move(entry));
            return nullptr;
        }
        if (anchor.sprite_width > 0 && anchor.sprite_height > 0 &&
            (entry.image.cols != anchor.sprite_width ||
             entry.image.rows != anchor.sprite_height)) {
            cv::Mat resized;
            cv::resize(entry.image, resized,
                       cv::Size(anchor.sprite_width, anchor.sprite_height), 0, 0,
                       cv::INTER_AREA);
            entry.image = resized;
        }

        cv::Scalar mean;
        cv::Scalar stddev;
        cv::meanStdDev(entry.image, mean, stddev);
        entry.stddev = static_cast<float>(stddev[0]);
        entry.loadable = true;
        return &sprites.emplace(anchor.sprite_path, std::move(entry)).first->second;
    }

    /// Grayscale base-space frame, converted once per (frame timestamp, size).
    const cv::Mat& grayFrame(const FrameView& frame, std::string* error) {
        if (!frame.valid()) {
            if (error != nullptr) *error = "invalid frame";
            return frame_gray;
        }
        if (!frame_gray.empty() && cached_ts == frame.timestamp_ms &&
            cached_width == frame.width && cached_height == frame.height) {
            return frame_gray;
        }

        cv::Mat rgba(frame.height, frame.width, CV_8UC4,
                     const_cast<uint8_t*>(frame.rgba_data), frame.stride);
        cv::cvtColor(rgba, frame_gray, cv::COLOR_RGBA2GRAY);

        const int base_w = info.base_width > 0 ? info.base_width : kDefaultBaseWidth;
        const int base_h = info.base_height > 0 ? info.base_height : kDefaultBaseHeight;
        if (frame.width != base_w || frame.height != base_h) {
            cv::Mat resized;
            cv::resize(frame_gray, resized, cv::Size(base_w, base_h), 0, 0,
                       cv::INTER_AREA);
            frame_gray = resized;
        }
        cached_width = frame.width;
        cached_height = frame.height;
        cached_ts = frame.timestamp_ms;
        return frame_gray;
    }

    /// Clamped search window for one anchor + mode (base coordinates).
    [[nodiscard]] cv::Rect searchWindow(const AnchorDef& anchor,
                                        SearchWindow window) const {
        const int base_w = info.base_width > 0 ? info.base_width : kDefaultBaseWidth;
        const int base_h = info.base_height > 0 ? info.base_height : kDefaultBaseHeight;
        if (window == SearchWindow::Aggressive || anchor.fullFrameSearch()) {
            return cv::Rect(0, 0, base_w, base_h);
        }
        const int pad = window == SearchWindow::Clam ? kClamPaddingPx
                                                     : kNormalPaddingPx;
        const int left = clampInt(anchor.roi.x - pad, 0, base_w);
        const int top = clampInt(anchor.roi.y - pad, 0, base_h);
        const int right = clampInt(anchor.roi.x + anchor.roi.width + pad, 0, base_w);
        const int bottom = clampInt(anchor.roi.y + anchor.roi.height + pad, 0, base_h);
        return cv::Rect(left, top, std::max(0, right - left),
                        std::max(0, bottom - top));
    }

    AnchorMatch matchUnlocked(const FrameView& frame, const AnchorDef& anchor,
                              SearchWindow window,
                              float threshold_override = 0.0f) {
        AnchorMatch match;
        const auto begin = std::chrono::steady_clock::now();

        // `threshold_override` is the *exact* bar for this query (upstream AALC
        // passes a per-call threshold to its image matchers): it may lower an
        // anchor (0.80 -> 0.75) and it may raise one (0.80 -> 0.90 for
        // `base/retry`, upstream `retry.py:231/239`).  The old
        // `std::min(anchor.threshold, threshold_override)` made raising
        // impossible, so the reconnect dialog was matched at 0.80.
        const float effective_threshold =
            threshold_override > 0.0f
                ? std::clamp(threshold_override, 0.10f, 0.99f)
                : anchor.threshold;

        std::string error;
        const cv::Mat& gray = grayFrame(frame, &error);
        if (gray.empty()) {
            match.error = error.empty() ? "no frame" : error;
            match.elapsed_ms = elapsedMs(begin);
            return match;
        }

        const SpriteEntry* sprite = spriteFor(anchor, &error);
        if (sprite == nullptr) {
            match.error = error.empty() ? "sprite unavailable" : error;
            match.elapsed_ms = elapsedMs(begin);
            return match;
        }
        if (sprite->stddev < 1.0f) {
            // A flat sprite correlates perfectly with any flat patch, which is
            // exactly the "grey loading screen" false positive AALC avoids.
            match.error = "sprite is featureless (stddev < 1)";
            match.elapsed_ms = elapsedMs(begin);
            return match;
        }

        const cv::Rect window_rect = searchWindow(anchor, window);
        if (window_rect.width < sprite->image.cols ||
            window_rect.height < sprite->image.rows ||
            window_rect.width <= 0 || window_rect.height <= 0) {
            match.error = "search window smaller than sprite";
            match.elapsed_ms = elapsedMs(begin);
            return match;
        }

        const cv::Mat patch = gray(window_rect);
        cv::Mat result;
        cv::matchTemplate(patch, sprite->image, result, cv::TM_CCOEFF_NORMED);
        if (result.empty()) {
            match.error = "matchTemplate produced an empty result";
            match.elapsed_ms = elapsedMs(begin);
            return match;
        }

        double min_value = 0.0;
        double max_value = 0.0;
        cv::Point min_loc;
        cv::Point max_loc;
        cv::minMaxLoc(result, &min_value, &max_value, &min_loc, &max_loc);
        (void)min_value;
        (void)min_loc;

        if (!std::isfinite(max_value)) {
            match.error = "non-finite correlation score";
            match.elapsed_ms = elapsedMs(begin);
            return match;
        }

        match.score = static_cast<float>(max_value);
        match.match_x = window_rect.x + max_loc.x;
        match.match_y = window_rect.y + max_loc.y;
        match.matched = match.score >= effective_threshold;

        // Drift correction: the manifest tap point is expressed against the
        // manifest ROI origin, so a match that moved inside the search window
        // still taps the pixel the asset author pointed at. `crop` entries have
        // no ROI and no tap, so they tap the centre of the matched sprite.
        if (anchor.has_tap) {
            match.tap_x = anchor.tap_x + (match.match_x - anchor.roi.x);
            match.tap_y = anchor.tap_y + (match.match_y - anchor.roi.y);
        } else {
            const int sprite_w = sprite->image.cols;
            const int sprite_h = sprite->image.rows;
            match.tap_x = match.match_x + sprite_w / 2;
            match.tap_y = match.match_y + sprite_h / 2;
        }
        match.elapsed_ms = elapsedMs(begin);
        return match;
    }

    /// Multi-target search: `matchTemplate` over the whole frame + greedy NMS
    /// (upstream AALC's `image_with_multiple_targets`).
    std::vector<AnchorMatch> matchMultiTargetsUnlocked(const FrameView& frame,
                                                       const AnchorDef& anchor,
                                                       float threshold,
                                                       int min_dist_px,
                                                       std::string* error) {
        std::vector<AnchorMatch> out;
        if (error != nullptr) error->clear();

        std::string frame_error;
        const cv::Mat& gray = grayFrame(frame, &frame_error);
        if (gray.empty()) {
            if (error != nullptr) *error = frame_error.empty() ? "no frame" : frame_error;
            return out;
        }

        std::string sprite_error;
        const SpriteEntry* sprite = spriteFor(anchor, &sprite_error);
        if (sprite == nullptr) {
            if (error != nullptr) {
                *error = sprite_error.empty() ? "sprite unavailable" : sprite_error;
            }
            return out;
        }
        if (sprite->stddev < 1.0f) {
            if (error != nullptr) *error = "sprite is featureless (stddev < 1)";
            return out;
        }
        if (gray.cols < sprite->image.cols || gray.rows < sprite->image.rows) {
            if (error != nullptr) *error = "sprite larger than frame";
            return out;
        }

        // Same exact-override semantics as `matchUnlocked`: a positive
        // `threshold` replaces the manifest threshold for this query (it can
        // raise it as well as lower it).
        const float effective_threshold =
            threshold > 0.0f ? std::clamp(threshold, 0.10f, 0.99f)
                             : anchor.threshold;

        cv::Mat result;
        cv::matchTemplate(gray, sprite->image, result, cv::TM_CCOEFF_NORMED);
        if (result.empty()) {
            if (error != nullptr) *error = "matchTemplate produced an empty result";
            return out;
        }

        // Greedy NMS: repeatedly take the best hit, then blank its neighbourhood
        // so the next hit is a *different* on-screen instance.
        constexpr int kMaxTargets = 16;
        constexpr double kScoreFloor = 0.30;
        const int dist = std::max(1, min_dist_px);
        for (int iteration = 0; iteration < kMaxTargets; ++iteration) {
            double max_value = 0.0;
            cv::Point max_loc;
            cv::minMaxLoc(result, nullptr, &max_value, nullptr, &max_loc);
            if (!std::isfinite(max_value) || max_value < std::max<double>(effective_threshold, kScoreFloor)) {
                break;
            }

            AnchorMatch match;
            match.score = static_cast<float>(max_value);
            match.match_x = max_loc.x;
            match.match_y = max_loc.y;
            match.matched = match.score >= effective_threshold;
            if (anchor.has_tap) {
                match.tap_x = anchor.tap_x + (match.match_x - anchor.roi.x);
                match.tap_y = anchor.tap_y + (match.match_y - anchor.roi.y);
            } else {
                match.tap_x = match.match_x + sprite->image.cols / 2;
                match.tap_y = match.match_y + sprite->image.rows / 2;
            }
            out.push_back(match);

            const int x0 = std::max(0, max_loc.x - dist);
            const int y0 = std::max(0, max_loc.y - dist);
            const int x1 = std::min(result.cols, max_loc.x + dist + 1);
            const int y1 = std::min(result.rows, max_loc.y + dist + 1);
            result(cv::Rect(x0, y0, x1 - x0, y1 - y0)).setTo(0.0f);
        }

        return out;
    }
#else  // !AALC_WITH_OPENCV
    AnchorMatch matchUnlocked(const FrameView& /*frame*/,
                              const AnchorDef& /*anchor*/,
                              SearchWindow /*window*/,
                              float /*threshold_override*/ = 0.0f) {
        AnchorMatch match;
        match.error = "native matching disabled (built without AALC_WITH_OPENCV)";
        return match;
    }

    std::vector<AnchorMatch> matchMultiTargetsUnlocked(const FrameView& /*frame*/,
                                                       const AnchorDef& /*anchor*/,
                                                       float /*threshold*/,
                                                       int /*min_dist_px*/,
                                                       std::string* error) {
        if (error != nullptr) {
            *error = "native matching disabled (built without AALC_WITH_OPENCV)";
        }
        return {};
    }
#endif

    /// Variants of `id` in preference order. See AnchorEngine::variantCandidates.
    std::vector<AnchorDef> variantCandidatesUnlocked(
        const std::string& id, const std::vector<std::string>& locales) const {
        std::vector<AnchorDef> candidates;

        auto locale_known = [&locales](const AnchorDef& anchor) {
            for (const std::string& locale : locales) {
                if (anchor.locale == locale) return true;
            }
            return false;
        };

        // default theme first, then dark, then exotic themes.
        for (int theme_rank = 0; theme_rank < 3; ++theme_rank) {
            for (const std::string& locale : locales) {
                for (const AnchorDef& anchor : anchors) {
                    if (anchor.id != id) continue;
                    if (themeRank(anchor.theme) != theme_rank) continue;
                    if (anchor.locale != locale) continue;
                    candidates.push_back(anchor);
                }
            }
            // Locales outside the caller's list only as a last resort.
            for (const AnchorDef& anchor : anchors) {
                if (anchor.id != id) continue;
                if (themeRank(anchor.theme) != theme_rank) continue;
                if (locale_known(anchor)) continue;
                candidates.push_back(anchor);
            }
        }
        return candidates;
    }

    AnchorMatch matchBestVariantUnlocked(const FrameView& frame, const std::string& id,
                                         const std::vector<std::string>& locales,
                                         SearchWindow window,
                                         float threshold_override, AnchorDef* out_anchor,
                                         float high_confidence) {
        AnchorMatch best;
        best.error.clear();
        bool have_best = false;

        for (const AnchorDef& anchor : variantCandidatesUnlocked(id, locales)) {
            const SearchWindow effective_window =
                anchor.fullFrameSearch() ? SearchWindow::Aggressive : window;
            AnchorMatch match =
                matchUnlocked(frame, anchor, effective_window, threshold_override);
            if (!match.error.empty()) {
                if (!have_best) best.error = match.error;
                continue;
            }
            if (!have_best || match.score > best.score) {
                best = match;
                have_best = true;
                if (out_anchor != nullptr) *out_anchor = anchor;
            }
            if (match.matched && match.score >= high_confidence) break;
        }
        return best;
    }

    /// Step 0 of the enkephalin ladder: `base/connecting_assets` and the two
    /// "waiting" screens are wait-only, the recoverable dialogs are tapped away.
    /// Guard matching always runs (even during a cooldown): a modal that blocks
    /// the whole screen must be cleared before anything else is considered.
    void gatherGuardsUnlocked(const FrameView& frame,
                              const std::vector<std::string>& locales,
                              EnkephalinObservation& obs) {
        for (const char* id : {kGuardConnecting, "base/waiting_assets",
                               "base/waiting_2_assets"}) {
            AnchorDef anchor;
            const AnchorMatch m = matchBestVariantUnlocked(
                frame, id, locales, SearchWindow::Normal, 0.0f, &anchor, 0.88f);
            if (!m.error.empty() || !m.matched) continue;
            obs.guard_wait = true;
            obs.guard_anchor = id;
            obs.guard_x = m.tap_x;
            obs.guard_y = m.tap_y;
            return;
        }
        // The reconnect dialogs need upstream's stricter bar: `retry.py` clicks
        // both `base/retry.png` and `base/try_again.png` with `threshold=0.9`,
        // so their manifest 0.80 must be *raised*, not taken as a ceiling.
        struct GuardProbe {
            const char* id;
            float threshold;
        };
        const GuardProbe tap_guards[] = {
            {kGuardRetry, 0.90f},
            {kGuardTryAgain, 0.90f},
            {kGuardUpdateClose, 0.0f},
            {kGuardRenewConfirm, 0.0f},
            {"base/notification_close_assets", 0.0f},
        };
        for (const GuardProbe& guard : tap_guards) {
            AnchorDef anchor;
            const AnchorMatch m = matchBestVariantUnlocked(
                frame, guard.id, locales, SearchWindow::Normal, guard.threshold,
                &anchor, 0.88f);
            if (!m.error.empty() || !m.matched) continue;
            obs.guard_tap = true;
            obs.guard_anchor = guard.id;
            obs.guard_x = m.tap_x;
            obs.guard_y = m.tap_y;
            return;
        }
    }

    /// Steps 1/2 of the enkephalin ladder: the dialog controls first, and the
    /// lobby module button only while the dialog is closed *and* nothing inside
    /// it has been clicked yet. That interlock is what stops the tap loop.
    void gatherPanelUnlocked(const FrameView& frame,
                             const std::vector<std::string>& locales,
                             EnkephalinObservation& obs, bool allow_lobby_box) {
        struct Probe {
            const char* id;
            float* score;
            int* x;
            int* y;
        };
        const Probe probes[] = {
            {kPanelAllIn, &obs.all_in_score, &obs.all_in_x, &obs.all_in_y},
            {kPanelConfirm, &obs.confirm_score, &obs.confirm_x, &obs.confirm_y},
            {kPanelCancel, &obs.cancel_score, &obs.cancel_x, &obs.cancel_y},
            {kPanelUseLunacy, &obs.use_lunacy_score, &obs.use_lunacy_x,
             &obs.use_lunacy_y},
        };
        for (const Probe& probe : probes) {
            *probe.score = -1.0f;
            *probe.x = 0;
            *probe.y = 0;
            AnchorDef anchor;
            const AnchorMatch m = matchBestVariantUnlocked(
                frame, probe.id, locales, SearchWindow::Clam,
                kEnkephalinPanelThreshold, &anchor, 0.93f);
            if (!m.error.empty()) continue;
            *probe.score = m.score;
            *probe.x = m.tap_x;
            *probe.y = m.tap_y;
        }

        obs.box_score = -1.0f;
        obs.box_x = 0;
        obs.box_y = 0;
        if (!allow_lobby_box || obs.panelOpen()) return;

        AnchorDef anchor;
        const AnchorMatch m = matchBestVariantUnlocked(
            frame, kEnkephalinBox, locales, SearchWindow::Normal,
            kEnkephalinBoxThreshold, &anchor, 0.95f);
        if (m.error.empty()) {
            obs.box_score = m.score;
            obs.box_x = m.tap_x;
            obs.box_y = m.tap_y;
        }
    }

    std::vector<AnchorDef> anchors;
};

// ---------------------------------------------------------------------------
// Construction / manifest
// ---------------------------------------------------------------------------

AnchorEngine::AnchorEngine(std::string resource_dir)
    : impl_(std::make_unique<Impl>()) {
    impl_->resource_dir = std::move(resource_dir);
    impl_->info.base_width = kDefaultBaseWidth;
    impl_->info.base_height = kDefaultBaseHeight;
}

AnchorEngine::~AnchorEngine() = default;

std::string AnchorEngine::defaultResourceDir() { return "/data/local/tmp/aalc"; }

std::vector<std::string> AnchorEngine::knownAnchorIds() {
    std::vector<std::string> out;
    out.reserve(sizeof(kKnownIds) / sizeof(kKnownIds[0]));
    for (const char* id : kKnownIds) out.emplace_back(id);
    return out;
}

std::vector<std::string> AnchorEngine::knownLocales() {
    std::vector<std::string> out;
    out.reserve(sizeof(kKnownLocales) / sizeof(kKnownLocales[0]));
    for (const char* locale : kKnownLocales) out.emplace_back(locale);
    return out;
}

bool AnchorEngine::parseManifest(std::string_view json, std::string* error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);

    auto fail = [error](const std::string& message) {
        if (error != nullptr) *error = message;
        return false;
    };

    std::string parse_error;
    const jsonlite::Value root = jsonlite::parse(json, &parse_error);
    if (!parse_error.empty()) return fail("anchors.json: " + parse_error);
    if (!root.isObject()) return fail("anchors.json: root must be an object");

    AnchorManifestInfo info;
    info.manifest_path = impl_->info.manifest_path;
    info.base_width = kDefaultBaseWidth;
    info.base_height = kDefaultBaseHeight;
    if (const jsonlite::Value* v = root.find("base_width"); v != nullptr) {
        info.base_width = static_cast<int>(v->asNumber(kDefaultBaseWidth));
    }
    if (const jsonlite::Value* v = root.find("base_height"); v != nullptr) {
        info.base_height = static_cast<int>(v->asNumber(kDefaultBaseHeight));
    }
    if (const jsonlite::Value* v = root.findAny({"upstream_rev", "upstream"})) {
        info.upstream_rev = std::string(v->asString());
    }

    const jsonlite::Value* anchors_value = root.find("anchors");
    if (anchors_value == nullptr || !anchors_value->isArray()) {
        return fail("anchors.json: missing 'anchors' array");
    }

    std::vector<AnchorDef> parsed;
    parsed.reserve(anchors_value->size());

    for (std::size_t i = 0; i < anchors_value->size(); ++i) {
        const jsonlite::Value& item = anchors_value->at(i);
        if (!item.isObject()) continue;

        AnchorDef anchor;
        if (const jsonlite::Value* v = item.find("id")) anchor.id = std::string(v->asString());
        if (const jsonlite::Value* v = item.find("locale")) anchor.locale = std::string(v->asString());
        if (const jsonlite::Value* v = item.find("theme")) anchor.theme = std::string(v->asString());
        if (const jsonlite::Value* v = item.find("kind")) anchor.kind = std::string(v->asString());
        if (const jsonlite::Value* v = item.findAny({"sprite", "sprite_path"})) {
            anchor.sprite = std::string(v->asString());
        }
        if (const jsonlite::Value* v = item.find("roi")) {
            const std::vector<double> roi = v->asNumberArray();
            if (roi.size() >= 4) {
                anchor.roi.x = static_cast<int>(roi[0]);
                anchor.roi.y = static_cast<int>(roi[1]);
                anchor.roi.width = static_cast<int>(roi[2]);
                anchor.roi.height = static_cast<int>(roi[3]);
            }
        }
        if (const jsonlite::Value* v = item.find("tap")) {
            const std::vector<double> tap = v->asNumberArray();
            if (tap.size() >= 2) {
                anchor.tap_x = static_cast<int>(tap[0]);
                anchor.tap_y = static_cast<int>(tap[1]);
                anchor.has_tap = true;
            }
        }
        if (const jsonlite::Value* v = item.find("sprite_size")) {
            const std::vector<double> size = v->asNumberArray();
            if (size.size() >= 2) {
                anchor.sprite_width = static_cast<int>(size[0]);
                anchor.sprite_height = static_cast<int>(size[1]);
            }
        }
        if (const jsonlite::Value* v = item.find("threshold")) {
            anchor.threshold = static_cast<float>(v->asNumber(0.80f));
        }
        if (anchor.threshold <= 0.0f || anchor.threshold > 1.0f) {
            anchor.threshold = 0.80f;
        }
        if (anchor.kind.empty()) anchor.kind = "anchor";
        if (anchor.locale.empty()) anchor.locale = "share";
        if (anchor.id.empty() || anchor.sprite.empty()) continue;
        // `anchor` entries need a fixed ROI; `crop` entries (upstream AALC's
        // free-floating sprites) are searched full-frame and carry no ROI.
        // Dropping those used to silently lose all 257 crop templates
        // (luxcavation/exp_enter, battle/win_rate_card, mirror/shop/*, event/*).
        const bool is_crop = anchor.kind == "crop";
        if (!is_crop && (anchor.roi.width <= 0 || anchor.roi.height <= 0)) continue;

        anchor.sprite_path = resolveSpritePath(impl_->resource_dir, anchor.sprite);
        if (anchor.sprite_width <= 0) {
            anchor.sprite_width = anchor.roi.width > 0 ? anchor.roi.width : 0;
        }
        if (anchor.sprite_height <= 0) {
            anchor.sprite_height = anchor.roi.height > 0 ? anchor.roi.height : 0;
        }
        if (!anchor.has_tap && anchor.roi.width > 0 && anchor.roi.height > 0) {
            // No explicit tap point: default to the ROI centre. Crop entries keep
            // has_tap == false so the match centre of the found sprite is used.
            anchor.tap_x = anchor.roi.x + anchor.roi.width / 2;
            anchor.tap_y = anchor.roi.y + anchor.roi.height / 2;
            anchor.has_tap = true;
        }
        parsed.push_back(std::move(anchor));
    }

    info.anchor_count = parsed.size();
    std::vector<std::string> locales;
    for (const AnchorDef& anchor : parsed) {
        if (std::find(locales.begin(), locales.end(), anchor.locale) == locales.end()) {
            locales.push_back(anchor.locale);
        }
    }
    info.locale_count = locales.size();

    impl_->anchors = std::move(parsed);
    impl_->info = std::move(info);
    impl_->manifest_loaded = !impl_->anchors.empty();
    if (!impl_->manifest_loaded) {
        return fail("anchors.json: no usable anchor entries");
    }
    if (error != nullptr) error->clear();
    return true;
}

bool AnchorEngine::loadAssets(std::string* error) {
    std::string base = impl_->resource_dir;
    if (base.empty()) base = defaultResourceDir();
    std::string manifest_path = base;
    if (!manifest_path.empty() && manifest_path.back() == '/') manifest_path.pop_back();
    manifest_path += "/assets/anchors.json";

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->info.manifest_path = manifest_path;
        if (impl_->resource_dir.empty()) impl_->resource_dir = base;
    }

    std::string read_error;
    const std::string json = jsonlite::readFile(manifest_path, &read_error);
    if (json.empty()) {
        if (error != nullptr) {
            *error = read_error.empty() ? "anchors.json is empty: " + manifest_path
                                        : read_error;
        }
        return false;
    }
    return parseManifest(json, error);
}

bool AnchorEngine::manifestLoaded() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->manifest_loaded;
}

bool AnchorEngine::nativeMatching() const { return kNativeMatching; }

const AnchorManifestInfo& AnchorEngine::info() const { return impl_->info; }

const std::string& AnchorEngine::resourceDir() const { return impl_->resource_dir; }

std::vector<AnchorDef> AnchorEngine::allAnchors() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->anchors;
}

AnchorDef AnchorEngine::anchorById(std::string_view id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const AnchorDef& anchor : impl_->anchors) {
        if (anchor.id == id) return anchor;
    }
    return AnchorDef{};
}

AnchorDef AnchorEngine::anchorByIdLocale(std::string_view id,
                                         std::string_view locale) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const AnchorDef& anchor : impl_->anchors) {
        if (anchor.id == id && anchor.locale == locale) return anchor;
    }
    return AnchorDef{};
}

std::vector<std::string> AnchorEngine::preferredLocales() {
    std::vector<std::string> out;
    out.reserve(sizeof(kPreferenceLocales) / sizeof(kPreferenceLocales[0]));
    for (const char* locale : kPreferenceLocales) out.emplace_back(locale);
    return out;
}

std::vector<AnchorDef> AnchorEngine::variantCandidates(
    std::string_view id, const std::vector<std::string>& locales) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->variantCandidatesUnlocked(std::string(id), locales);
}

AnchorMatch AnchorEngine::matchBestVariant(const FrameView& frame,
                                           std::string_view id,
                                           const std::vector<std::string>& locales,
                                           SearchWindow window,
                                           float min_threshold_override,
                                           AnchorDef* out_anchor,
                                           float high_confidence) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->matchBestVariantUnlocked(frame, std::string(id), locales, window,
                                           min_threshold_override, out_anchor,
                                           high_confidence);
}

std::vector<AnchorMatch> AnchorEngine::matchMultiTargets(
    const FrameView& frame, std::string_view id,
    const std::vector<std::string>& locales, float threshold, int min_dist_px,
    AnchorDef* out_anchor, std::string* error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);

    const AnchorDef anchor = [&] {
        const std::vector<AnchorDef> candidates =
            impl_->variantCandidatesUnlocked(std::string(id), locales);
        return candidates.empty() ? AnchorDef{} : candidates.front();
    }();

    if (error != nullptr) error->clear();
    if (!anchor.valid()) {
        if (error != nullptr) *error = "no manifest variant for " + std::string(id);
        return {};
    }
    if (out_anchor != nullptr) *out_anchor = anchor;
    return impl_->matchMultiTargetsUnlocked(frame, anchor, threshold, min_dist_px,
                                            error);
}

EnkephalinObservation AnchorEngine::observeEnkephalin(const FrameView& frame,
                                                       bool include_panel,
                                                       bool include_lobby_box) {
    std::lock_guard<std::mutex> lock(impl_->mutex);

    EnkephalinObservation obs;
    const std::vector<std::string> locales = preferredLocales();
    impl_->gatherGuardsUnlocked(frame, locales, obs);
    if (include_panel && !obs.guard_wait && !obs.guard_tap) {
        impl_->gatherPanelUnlocked(frame, locales, obs, include_lobby_box);
    }
    return obs;
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------

AnchorMatch AnchorEngine::match(const FrameView& frame, const AnchorDef& anchor,
                                SearchWindow window) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->matchUnlocked(frame, anchor, window);
}

// ---------------------------------------------------------------------------
// Scan
// ---------------------------------------------------------------------------

std::string AnchorEngine::scanKnownAnchors(const FrameView& frame) {
    const auto begin = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(impl_->mutex);

    struct Hit {
        AnchorDef anchor;
        AnchorMatch match;
        SearchWindow window;
    };
    std::vector<Hit> hits;
    std::vector<std::string> missing;  // known ids with no manifest entry

    if (impl_->manifest_loaded) {
        for (const std::string& id : knownAnchorIds()) {
            bool found_for_id = false;
            for (const std::string& locale : knownLocales()) {
                for (const AnchorDef& anchor : impl_->anchors) {
                    if (anchor.id != id || anchor.locale != locale) continue;
                    found_for_id = true;
                    const SearchWindow window = anchor.fullFrameSearch()
                                                     ? SearchWindow::Aggressive
                                                     : SearchWindow::Normal;
                    hits.push_back(Hit{anchor, impl_->matchUnlocked(frame, anchor, window),
                                       window});
                }
            }
            if (!found_for_id) {
                // Some ids (base/retry, ...) exist only in a single locale.
                for (const AnchorDef& anchor : impl_->anchors) {
                    if (anchor.id != id) continue;
                    found_for_id = true;
                    hits.push_back(Hit{anchor,
                                       impl_->matchUnlocked(frame, anchor,
                                                            SearchWindow::Normal),
                                       SearchWindow::Normal});
                    break;
                }
            }
            if (!found_for_id) missing.push_back(id);
        }
    }

    std::size_t matched_count = 0;
    std::vector<const Hit*> top;
    top.reserve(hits.size());
    for (const Hit& hit : hits) {
        if (hit.match.matched) ++matched_count;
        if (!hit.match.error.empty()) continue;
        top.push_back(&hit);
    }
    std::stable_sort(top.begin(), top.end(), [](const Hit* a, const Hit* b) {
        return a->match.score > b->match.score;
    });
    if (top.size() > 5) top.resize(5);

    std::string json;
    json += "{";
    json += jsonlite::member("ok", "true") + ",";
    json += jsonlite::member("engine", jsonlite::quote("aalc_anchor_engine")) + ",";
    json += jsonlite::member("native_matching", jsonlite::boolean(kNativeMatching));
    json += ",";
    json += jsonlite::member("resource_dir", jsonlite::quote(impl_->resource_dir));
    json += ",";
    json += jsonlite::member("manifest",
                             "{" + jsonlite::member("path", jsonlite::quote(
                                        impl_->info.manifest_path)) +
                                 "," +
                                 jsonlite::member("loaded", jsonlite::boolean(impl_->manifest_loaded)) +
                                 "," +
                                 jsonlite::member("anchor_count",
                                                  std::to_string(impl_->info.anchor_count)) +
                                 "," +
                                 jsonlite::member("locale_count",
                                                  std::to_string(impl_->info.locale_count)) +
                                 "," +
                                 jsonlite::member(
                                     "base", jsonIntArray({impl_->info.base_width,
                                                           impl_->info.base_height})) +
                                 "," +
                                 jsonlite::member("upstream_rev",
                                                  jsonlite::quote(impl_->info.upstream_rev)) +
                                 "," +
                                 jsonlite::member("error", jsonlite::quote(impl_->info.error)) +
                                 "}");
    json += ",";
    json += jsonlite::member("frame", "{" +
                                     jsonlite::member("width", std::to_string(frame.width)) +
                                     "," +
                                     jsonlite::member("height", std::to_string(frame.height)) +
                                     "}");
    json += ",";
    json += jsonlite::member("known_count", std::to_string(hits.size()));
    json += ",";
    json += jsonlite::member("matched_count", std::to_string(matched_count));
    json += ",";
    json += jsonlite::member("elapsed_ms", jsonlite::number(elapsedMs(begin), 3));
    json += ",";

    json += "\"results\":[";
    for (std::size_t i = 0; i < hits.size(); ++i) {
        const Hit& hit = hits[i];
        if (i != 0) json += ",";
        json += "{" + jsonlite::member("id", jsonlite::quote(hit.anchor.id)) + "," +
                jsonlite::member("locale", jsonlite::quote(hit.anchor.locale)) + "," +
                jsonlite::member("kind", jsonlite::quote(hit.anchor.kind)) + "," +
                jsonlite::member("window", jsonlite::quote(windowName(hit.window))) + "," +
                jsonlite::member("matched", jsonlite::boolean(hit.match.matched)) + "," +
                jsonlite::member("score", jsonlite::number(hit.match.score, 4)) + "," +
                jsonlite::member("threshold", jsonlite::number(hit.anchor.threshold, 3)) +
                "," +
                jsonlite::member("match", jsonPoint(hit.match.match_x,
                                                     hit.match.match_y)) + "," +
                jsonlite::member("tap", jsonPoint(hit.match.tap_x, hit.match.tap_y)) + "," +
                jsonlite::member("roi", jsonRect(hit.anchor.roi)) + "," +
                jsonlite::member("sprite", jsonlite::quote(hit.anchor.sprite)) + "," +
                jsonlite::member("elapsed_ms", jsonlite::number(hit.match.elapsed_ms, 3)) +
                "," + jsonlite::member("error", jsonlite::quote(hit.match.error)) + "}";
    }
    json += "],";

    json += "\"top\":[";
    for (std::size_t i = 0; i < top.size(); ++i) {
        const Hit* hit = top[i];
        if (i != 0) json += ",";
        json += "{" + jsonlite::member("id", jsonlite::quote(hit->anchor.id)) + "," +
                jsonlite::member("locale", jsonlite::quote(hit->anchor.locale)) + "," +
                jsonlite::member("matched", jsonlite::boolean(hit->match.matched)) + "," +
                jsonlite::member("score", jsonlite::number(hit->match.score, 4)) + "," +
                jsonlite::member("tap", jsonPoint(hit->match.tap_x, hit->match.tap_y)) + "}";
    }
    json += "],";

    json += "\"missing\":[";
    for (std::size_t i = 0; i < missing.size(); ++i) {
        if (i != 0) json += ",";
        json += jsonlite::quote(missing[i]);
    }
    json += "],";

    const bool ok = impl_->manifest_loaded;
    json += jsonlite::member("ok", jsonlite::boolean(ok)) + ",";
    json += jsonlite::member(
        "error", jsonlite::quote(impl_->manifest_loaded
                                     ? std::string()
                                     : "anchors.json not loaded (assets missing?)"));
    json += "}";
    return json;
}

// ---------------------------------------------------------------------------
// Daily Enkephalin step
// ---------------------------------------------------------------------------

void AnchorEngine::resetDailyStep() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->enkephalin.reset();
    impl_->tap_gate.reset();
}

void AnchorEngine::setTapCooldownMs(int cooldown_ms) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->tap_gate.setCooldownMs(cooldown_ms);
}

void AnchorEngine::setClock(std::function<int64_t()> now_ms) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->clock = std::move(now_ms);
}

std::string AnchorEngine::runDailyEnkephalinStep(const FrameView& frame,
                                                 IDeviceBridge& bridge,
                                                 bool dry_run) {
    const auto begin = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(impl_->mutex);

    const std::vector<std::string> locales = preferredLocales();
    const int64_t now = impl_->nowMs();

    EnkephalinObservation obs;
    EnkephalinDecision decision;
    decision.action = EnkephalinDecision::Action::Idle;
    decision.state = "LOBBY";
    decision.message = "nothing matched";

    std::string error;
    std::string anchor_id;
    std::string locale;
    std::string guard = "none";
    float score = 0.0f;
    bool matched = false;

    if (!impl_->manifest_loaded) {
        error = "anchors.json not loaded (assets missing)";
    } else if (!kNativeMatching) {
        error = "built without AALC_WITH_OPENCV";
    }

    if (error.empty()) {
        // ---- step 0: global guards ----------------------------------------
        impl_->gatherGuardsUnlocked(frame, locales, obs);

        if (obs.guard_tap && !impl_->tap_gate.ready(now)) {
            // Never re-tap a guard dialog inside the cooldown window.
            decision.action = EnkephalinDecision::Action::Wait;
            decision.state = "COOLDOWN";
            decision.anchor = obs.guard_anchor;
            decision.message = "tap cooldown: guard dialog already handled";
            anchor_id = obs.guard_anchor;
            matched = true;
            guard = "cooldown";
        } else if (obs.guard_wait || obs.guard_tap) {
            anchor_id = obs.guard_anchor;
            matched = true;
            if (obs.guard_anchor == kGuardConnecting) {
                guard = "connecting";
            } else if (obs.guard_anchor == kGuardRetry ||
                       obs.guard_anchor == kGuardTryAgain) {
                guard = "retry";
            } else if (obs.guard_anchor == kGuardUpdateClose) {
                guard = "update_close";
            } else if (obs.guard_anchor == kGuardRenewConfirm) {
                guard = "renew_confirm";
            } else if (obs.guard_wait) {
                guard = "waiting";
            } else {
                guard = "notification_close";
            }
            decision = impl_->enkephalin.decide(obs);
        } else if (!impl_->tap_gate.ready(now)) {
            // Post-tap cooldown: never decide (and above all never tap) while
            // the UI is still animating. Second half of the tap-loop fix.
            decision.action = EnkephalinDecision::Action::Wait;
            decision.state = "COOLDOWN";
            decision.message = "tap cooldown: waiting for the UI to settle";
        } else {
            // ---- steps 1/2: panel controls, then the lobby button ----------
            impl_->gatherPanelUnlocked(frame, locales, obs,
                                       !impl_->enkephalin.allInClicked());

            matched = obs.panelOpen() || obs.boxVisible();
            struct Scored {
                const char* id;
                float value;
            };
            const Scored scored[] = {
                {kPanelAllIn, obs.all_in_score},
                {kPanelConfirm, obs.confirm_score},
                {kPanelCancel, obs.cancel_score},
                {kPanelUseLunacy, obs.use_lunacy_score},
                {kEnkephalinBox, obs.box_score},
            };
            for (const Scored& entry : scored) {
                if (entry.value > score) {
                    score = entry.value;
                    if (anchor_id.empty()) anchor_id = entry.id;
                }
            }
            decision = impl_->enkephalin.decide(obs);
        }

        if (!decision.anchor.empty()) anchor_id = decision.anchor;
        if (decision.action == EnkephalinDecision::Action::Done) matched = true;
    }

    const bool wants_tap = decision.action == EnkephalinDecision::Action::Tap;
    bool tapped = false;
    if (wants_tap) {
        if (dry_run) {
            decision.message += " (dry run: tap not executed)";
            impl_->tap_gate.noteTap(now, decision.wait_ms);
        } else {
            tapped = bridge.tap(decision.x, decision.y, 60);
            impl_->tap_gate.noteTap(now, decision.wait_ms);
            if (!tapped) decision.message += " (bridge rejected the tap)";
        }
    } else if (decision.wait_ms > 0) {
        impl_->tap_gate.hold(now, decision.wait_ms);
    }

    const char* action_name = "idle";
    switch (decision.action) {
        case EnkephalinDecision::Action::Tap: action_name = "tap"; break;
        case EnkephalinDecision::Action::Wait: action_name = "wait"; break;
        case EnkephalinDecision::Action::Done: action_name = "done"; break;
        case EnkephalinDecision::Action::Idle: action_name = "idle"; break;
    }
    if (!error.empty()) action_name = "error";

    const int step_index = dailyStepIndex(decision.state);

    std::string json;
    json += "{";
    json += jsonlite::member("ok", jsonlite::boolean(error.empty())) + ",";
    json += jsonlite::member("engine", jsonlite::quote("aalc_daily_enkephalin")) + ",";
    json += jsonlite::member("state", jsonlite::quote(decision.state)) + ",";
    json += jsonlite::member("step", jsonlite::quote(dailyStepName(step_index))) + ",";
    json += jsonlite::member("step_index", std::to_string(step_index)) + ",";
    json += jsonlite::member("next_step", jsonlite::quote(dailyStepName(step_index))) +
            ",";
    json += jsonlite::member("action", jsonlite::quote(action_name)) + ",";
    json += jsonlite::member("anchor", jsonlite::quote(anchor_id)) + ",";
    json += jsonlite::member("locale", jsonlite::quote(locale)) + ",";
    json += jsonlite::member("guard", jsonlite::quote(guard)) + ",";
    json += jsonlite::member("matched", jsonlite::boolean(matched)) + ",";
    json += jsonlite::member("score", jsonlite::number(score, 4)) + ",";
    json += jsonlite::member("tap", jsonPoint(decision.x, decision.y)) + ",";
    json += jsonlite::member("dry_run", jsonlite::boolean(dry_run)) + ",";
    json += jsonlite::member("tapped", jsonlite::boolean(tapped)) + ",";
    json += jsonlite::member("all_in_clicked",
                             jsonlite::boolean(impl_->enkephalin.allInClicked())) +
            ",";
    json += jsonlite::member("confirm_clicked",
                             jsonlite::boolean(impl_->enkephalin.confirmClicked())) +
            ",";
    json += jsonlite::member("done", jsonlite::boolean(impl_->enkephalin.done())) + ",";
    json += jsonlite::member("cooldown_remaining_ms",
                             std::to_string(impl_->tap_gate.remainingMs(now))) + ",";
    json += jsonlite::member("message", jsonlite::quote(decision.message)) + ",";
    json += jsonlite::member("error", jsonlite::quote(error)) + ",";
    json += jsonlite::member("elapsed_ms", jsonlite::number(elapsedMs(begin), 3));
    json += "}";
    return json;
}

}  // namespace aalc
