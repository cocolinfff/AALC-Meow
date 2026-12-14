// AALC-Android — AALC anchor-driven daily/lobby engine (RFC-001 §6.3).
//
// This is the native mirror of upstream AALC's anchor pipeline, minus the
// YAML/asset-packing layer:
//
//   assets/anchors.json   one manifest entry per anchor variant
//                         (id + locale + theme + kind + sprite + roi + tap + threshold)
//   assets/sprites/...    grayscale PNG sprites rendered at 1280x720
//   models/best.onnx      Mirror Dungeon map node detector (separate engine)
//
// Matching semantics are upstream AALC's:
//   * the incoming 1280x720 RGBA frame is converted to grayscale ONCE per frame
//   * `cv::matchTemplate(..., cv::TM_CCOEFF_NORMED)` inside one of three windows
//       clam       -> roi grown by +-30 px   (tight, fast, "the anchor should be here")
//       normal     -> roi grown by +-100 px  ("the anchor moved a bit")
//       aggressive -> the whole 1280x720 frame (also used for `kind == "crop"`)
//   * the tap point is the manifest's `tap` offset by the delta between the
//     matched position and the manifest `roi` origin, so a match that drifts
//     inside the search window still taps the right pixel.
//
// Without OpenCV (host builds / CI) the manifest still parses and every query
// answers with a well-formed "matching disabled" JSON document: the host test
// suite asserts on that instead of on pixels.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "aalc/device_bridge.hpp"
#include "aalc/task_flow.hpp"
#include "aalc/vision.hpp"

namespace aalc {

/// Where in the frame the anchor may sit.
enum class SearchWindow : int {
    Clam = 0,        ///< roi +-30 px
    Normal = 1,      ///< roi +-100 px
    Aggressive = 2,  ///< the whole frame
};

/// One manifest anchor variant.
struct AnchorDef {
    std::string id;          ///< e.g. "home/drive_assets"
    std::string locale;      ///< en / share / zh_cn
    std::string theme;       ///< default / dark / ...
    std::string kind;        ///< "anchor" | "crop"
    std::string sprite;      ///< manifest-relative path
    std::string sprite_path; ///< absolute path resolved at load time
    Rect roi;                ///< base-coordinate ROI the sprite was cut from
    int tap_x = 0;           ///< base-coordinate tap offset (ROI-relative)
    int tap_y = 0;
    bool has_tap = false;    ///< false => tap the *matched* sprite centre
    int sprite_width = 0;    ///< manifest sprite_size (0 = use the PNG size)
    int sprite_height = 0;
    float threshold = 0.80f;

    /// `kind == "crop"` entries legitimately carry no `roi` (upstream AALC
    /// harvests those sprites with a full-frame search), so they are valid too.
    [[nodiscard]] bool valid() const noexcept {
        return !id.empty() && !sprite_path.empty() &&
               (fullFrameSearch() || (roi.width > 0 && roi.height > 0));
    }

    /// `kind == "crop"` always searches the whole frame (upstream AALC parity).
    [[nodiscard]] bool fullFrameSearch() const noexcept { return kind == "crop"; }
};

/// One template search result, in base (1280x720) coordinates.
struct AnchorMatch {
    bool matched = false;
    float score = 0.0f;
    int match_x = 0;  ///< best match top-left
    int match_y = 0;
    int tap_x = 0;    ///< tap point after drift correction
    int tap_y = 0;
    double elapsed_ms = 0.0;
    std::string error;  ///< non-empty when the template could not be searched
};

/// Manifest summary, exposed for diagnostics/telemetry.
struct AnchorManifestInfo {
    int base_width = 1280;
    int base_height = 720;
    std::string upstream_rev;
    std::size_t anchor_count = 0;
    std::size_t locale_count = 0;
    std::string manifest_path;
    std::string error;
};

/**
 * Lazy-loading anchor engine: sprite PNGs are decoded on first use and cached
 * for the life of the process (each sprite is a few KB of grayscale).
 *
 * Threading: one instance is used by one daemon process. Public methods are
 * internally serialised because the JNI one-shot calls (OCR / scan / daily)
 * arrive on binder/IO threads while the frame ticker may be running.
 */
class AnchorEngine {
public:
    explicit AnchorEngine(std::string resource_dir = std::string());
    ~AnchorEngine();

    AnchorEngine(const AnchorEngine&) = delete;
    AnchorEngine& operator=(const AnchorEngine&) = delete;

    /// Default phone-side asset root (`/data/local/tmp/aalc`).
    [[nodiscard]] static std::string defaultResourceDir();

    /// (Re)loads `<resourceDir>/assets/anchors.json`. Safe to call twice.
    bool loadAssets(std::string* error = nullptr);

    /// Parses a manifest document (no file IO) — used by loadAssets() and by
    /// the host test suite. `resource_dir` supplies the sprite path prefix.
    bool parseManifest(std::string_view json, std::string* error = nullptr);

    [[nodiscard]] bool manifestLoaded() const;
    [[nodiscard]] bool nativeMatching() const;  ///< true when OpenCV is compiled in
    [[nodiscard]] const AnchorManifestInfo& info() const;
    [[nodiscard]] const std::string& resourceDir() const;
    [[nodiscard]] std::vector<AnchorDef> allAnchors() const;

    /// First parsed variant with `id` ("" when absent).
    [[nodiscard]] AnchorDef anchorById(std::string_view id) const;

    /// First parsed variant with `id` + `locale` ("" when absent).
    [[nodiscard]] AnchorDef anchorByIdLocale(std::string_view id,
                                             std::string_view locale) const;

    /// All variants of `id`, ordered the way the engines try them:
    /// `theme == "default"` first, then `"dark"`, then any other theme; inside
    /// one theme the `locales` order wins, then the manifest order.
    ///
    /// This is the fix for the live-phone tap loop: `anchors.json` sorts
    /// alphabetically, so the *first* variant of `enkephalin/all_in_assets` is
    /// `dark` while `home/enkephalin_box_assets` only ships `default`. Preferring
    /// `default` makes every id resolvable on a default-theme game.
    [[nodiscard]] std::vector<AnchorDef> variantCandidates(
        std::string_view id, const std::vector<std::string>& locales) const;

    /// Best-scoring variant for `id` across every candidate from
    /// `variantCandidates`. Stops early on a high-confidence hit
    /// (`score >= high_confidence`) so the per-frame cost stays bounded.
    ///
    /// `min_threshold_override > 0` is the exact bar for this query only
    /// (upstream AALC's per-call `threshold`), clamped to `[0.10, 0.99]`; it may
    /// raise a manifest 0.80 anchor to 0.90 or lower it to 0.75. `0` keeps the
    /// manifest threshold.
    [[nodiscard]] AnchorMatch matchBestVariant(
        const FrameView& frame, std::string_view id,
        const std::vector<std::string>& locales,
        SearchWindow window = SearchWindow::Normal,
        float min_threshold_override = 0.0f, AnchorDef* out_anchor = nullptr,
        float high_confidence = 0.88f);

    /// Multi-target search (upstream AALC's `image_with_multiple_targets`):
    /// `matchTemplate` over the whole frame, then greedy non-maximum
    /// suppression with `min_dist_px` so the results are distinct instances
    /// (`luxcavation/exp_enter`, `luxcavation/thread_consume`, `pass/pass_coin`).
    /// Sorted by score (best first); never more than 16 hits.
    [[nodiscard]] std::vector<AnchorMatch> matchMultiTargets(
        const FrameView& frame, std::string_view id,
        const std::vector<std::string>& locales, float threshold = 0.0f,
        int min_dist_px = 40, AnchorDef* out_anchor = nullptr,
        std::string* error = nullptr);

    /// One frame's worth of enkephalin facts: global guards, the dialog controls
    /// and (optionally) the lobby module button. Shared by
    /// `runDailyEnkephalinStep` and the task runner so both use exactly one
    /// matcher configuration (thresholds, windows, `default`-theme preference).
    [[nodiscard]] EnkephalinObservation observeEnkephalin(const FrameView& frame,
                                                         bool include_panel = true,
                                                         bool include_lobby_box = true);

    /// One template search inside the requested window.
    [[nodiscard]] AnchorMatch match(const FrameView& frame, const AnchorDef& anchor,
                                    SearchWindow window = SearchWindow::Normal);

    /// Scans the built-in "known" anchor list (lobby / enkephalin / luxcavation
    /// / battle / global guards) across en+share+zh_cn and returns a JSON
    /// summary with matched flags, scores, taps and per-template latency.
    [[nodiscard]] std::string scanKnownAnchors(const FrameView& frame);

    /// AALC's `LOBBY -> ENKEPHALIN->MODULE` step. The step cursor is kept on the
    /// engine so a driving loop can feed frames and get one action per frame.
    /// `dry_run == true` never calls IDeviceBridge::tap (planned taps are logged
    /// in the returned JSON instead).
    [[nodiscard]] std::string runDailyEnkephalinStep(const FrameView& frame,
                                                     IDeviceBridge& bridge,
                                                     bool dry_run);

    /// Clears the daily step cursor (call when the loop (re)starts).
    void resetDailyStep();

    /// Post-tap settle time enforced by `runDailyEnkephalinStep` (ms).
    void setTapCooldownMs(int cooldown_ms);

    /// Clock seam for the host tests (defaults to `steadyNowMs`).
    void setClock(std::function<int64_t()> now_ms);

    /// Manifest ids the built-in scanners know about (diagnostics/tests).
    [[nodiscard]] static std::vector<std::string> knownAnchorIds();
    /// Locales the built-in scanners sweep.
    [[nodiscard]] static std::vector<std::string> knownLocales();
    /// Locale order every task runner uses (`share` first: it covers the
    /// language-neutral art, `en`/`zh_cn` only override the text-bearing bits).
    [[nodiscard]] static std::vector<std::string> preferredLocales();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace aalc
