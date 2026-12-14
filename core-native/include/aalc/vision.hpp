// AALC-Android — native core vision primitives (RFC-001 §6).
//
// Two deliberately tiny, allocation-free-when-hot pieces:
//
//   * FrameDiffFilter     — 1280x720 RGBA -> 160x90 luma, mean absolute diff.
//                           Static/loading frames are skipped in well under 1 ms.
//   * TemplateMatcher     — ROI-scoped normalized-SAD template search on the
//                           luma grid (optionally OpenCV TM_CCOEFF_NORMED when
//                           the AALC_WITH_OPENCV hook is enabled).
//
// Both operate on the shared 160x90 "luma grid" so the whole per-frame vision
// budget for a 1280x720 screen stays in the hundreds of microseconds instead
// of the 30 ms RFC-001 red line.

#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "aalc/device_bridge.hpp"

namespace aalc {

inline constexpr int kLumaCols = 160;
inline constexpr int kLumaRows = 90;
inline constexpr int kLumaPixels = kLumaCols * kLumaRows;
inline constexpr int kLumaIntegralStride = kLumaCols + 1;
inline constexpr int kLumaIntegralPixels = kLumaIntegralStride * (kLumaRows + 1);

/// Rectangle in *device* pixel space (the frame coordinate system).
struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    [[nodiscard]] constexpr bool empty() const noexcept {
        return width <= 0 || height <= 0;
    }
};

/// Rectangle in *luma grid* space (160 x 90 cells for a 1280x720 frame).
struct GridRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    [[nodiscard]] constexpr bool empty() const noexcept {
        return width <= 0 || height <= 0;
    }

    [[nodiscard]] constexpr int right() const noexcept { return x + width; }
    [[nodiscard]] constexpr int bottom() const noexcept { return y + height; }

    /// Grow the rectangle by `cells` on every side (may go out of bounds;
    /// consumers clamp before scanning).
    [[nodiscard]] constexpr GridRect expanded(int cells) const noexcept {
        return GridRect{x - cells, y - cells, width + 2 * cells, height + 2 * cells};
    }
};

/// RGBA -> luma using the BT.601 weights. 299 + 587 + 114 == 1000, so a grey
/// value `v` converts to exactly `v`. That round-trip is load bearing: it lets
/// synthetic scenes and template sprites agree bit for bit.
[[nodiscard]] inline constexpr uint8_t lumaOf(uint8_t r, uint8_t g,
                                              uint8_t b) noexcept {
    return static_cast<uint8_t>((299u * r + 587u * g + 114u * b) / 1000u);
}

/// RGB multipliers, 0..255, applied to a sprite intensity. Grey paint
/// (255,255,255) preserves the intensity exactly; coloured paint encodes a
/// solid hue while still producing a reproducible luma (used by the HSV guard).
struct PaintColor {
    uint8_t r = 255;
    uint8_t g = 255;
    uint8_t b = 255;
};

/// A sprite's *intensity* map, 0..255 per cell. Screen assets will eventually
/// come from PNGs; the MVP builds them procedurally so tests stay hermetic.
struct PatternSprite {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> intensity;

    [[nodiscard]] bool valid() const noexcept {
        return width > 0 && height > 0 &&
               intensity.size() == static_cast<std::size_t>(width) * height;
    }

    [[nodiscard]] uint8_t at(int x, int y) const noexcept {
        if (x < 0 || y < 0 || x >= width || y >= height) return 0;
        return intensity[static_cast<std::size_t>(y) * width + x];
    }
};

/// The luma patch the matcher searches for. Built from PatternSprite +
/// PaintColor, so a synthetic scene drawn with the same pair matches exactly.
struct LumaTemplate {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;

    [[nodiscard]] bool valid() const noexcept {
        return width > 0 && height > 0 &&
               pixels.size() == static_cast<std::size_t>(width) * height;
    }

    [[nodiscard]] uint8_t at(int x, int y) const noexcept {
        if (x < 0 || y < 0 || x >= width || y >= height) return 0;
        return pixels[static_cast<std::size_t>(y) * width + x];
    }
};

/// Convert a sprite + paint into the luma patch the matcher consumes.
[[nodiscard]] inline LumaTemplate makeLumaTemplate(const PatternSprite& sprite,
                                                   PaintColor paint) {
    LumaTemplate out;
    if (!sprite.valid()) return out;
    out.width = sprite.width;
    out.height = sprite.height;
    out.pixels.resize(sprite.intensity.size());
    for (std::size_t i = 0; i < sprite.intensity.size(); ++i) {
        const uint32_t k = sprite.intensity[i];
        const uint8_t r = static_cast<uint8_t>(paint.r * k / 255u);
        const uint8_t g = static_cast<uint8_t>(paint.g * k / 255u);
        const uint8_t b = static_cast<uint8_t>(paint.b * k / 255u);
        out.pixels[i] = lumaOf(r, g, b);
    }
    return out;
}

/// Downsampled luma of one frame plus its integral image (O(1) window sums).
struct LumaFrame {
    std::array<uint8_t, kLumaPixels> pixels{};
    std::array<uint32_t, kLumaIntegralPixels> integral{};
    int src_width = 0;
    int src_height = 0;

    [[nodiscard]] uint8_t at(int x, int y) const noexcept {
        return pixels[static_cast<std::size_t>(y) * kLumaCols + x];
    }

    /// Sum of the rectangular window starting at (x, y). Returns 0 when the
    /// window is out of bounds. Requires buildIntegral() to have run.
    [[nodiscard]] uint32_t windowSum(int x, int y, int w, int h) const noexcept;

    void buildIntegral() noexcept;

    /// Map a device-space rectangle onto the luma grid (clamped, never empty
    /// unless the input was empty or outside the frame).
    [[nodiscard]] GridRect deviceToGrid(const Rect& r) const noexcept;

    /// Map a (possibly fractional) luma-grid coordinate back to device px.
    /// Anchor centres use this so a 22-cell sprite starting at cell 99 lands
    /// exactly at device x = 880 on a 1280 wide frame.
    [[nodiscard]] int deviceX(double grid_x) const noexcept;
    [[nodiscard]] int deviceY(double grid_y) const noexcept;
};

/// Downscale RGBA to the 160x90 luma grid (point sampling at cell centres).
void downsampleToLuma(const FrameView& frame, LumaFrame& out) noexcept;

/// Cheap "did the screen change?" gate.
///
/// The first frame is always reported as changed. Every later frame is
/// compared against the previous *resampled* frame using mean absolute
/// difference over the whole luma grid. Loading spinners / static menus stay
/// below the default threshold of 2.0 and are skipped.
class FrameDiffFilter {
public:
    explicit FrameDiffFilter(uint32_t changed_threshold = 2) noexcept
        : threshold(changed_threshold) {}

    struct Result {
        bool changed = false;
        float mean_abs_diff = 0.0f;
    };

    /// Fills `out` (luma + integral) even when the frame is judged unchanged:
    /// callers reuse that grid for matching.
    Result analyze(const FrameView& frame, LumaFrame& out);

    void reset() noexcept;

    uint32_t threshold;

private:
    // Only the previous luma plane is needed to diff; keeping the integral
    // image too would copy ~72 KB per frame for nothing.
    std::array<uint8_t, kLumaPixels> previous_pixels_{};
    int previous_width_ = 0;
    int previous_height_ = 0;
    bool has_previous_ = false;
};

/// Result of one template search.
struct MatchResult {
    bool found = false;
    float score = 0.0f;
    int grid_x = 0;   ///< best top-left cell in the luma grid
    int grid_y = 0;
    int center_x = 0; ///< matched centre in device pixels
    int center_y = 0;
};

/// Optional colour sanity check (HSV hue band occupancy around a match).
/// `hue_deg < 0` disables it. Used to reject grey UI noise that happens to
/// correlate with a coloured anchor.
struct HsvSpec {
    int hue_deg = -1;
    int hue_tolerance_deg = 28;
    float min_saturation = 0.28f;
    float min_value = 0.10f;
    float min_ratio = 0.15f;

    [[nodiscard]] bool enabled() const noexcept { return hue_deg >= 0; }
};

/// Fraction of sampled pixels inside a device-space disc that fall in the
/// requested hue band. Sampling is strided so this costs < 0.2 ms.
[[nodiscard]] float hsvColorRatio(const FrameView& frame, int center_x,
                                  int center_y, int radius,
                                  const HsvSpec& spec) noexcept;

// ---------------------------------------------------------------------------
// Red-mask primitives (pure C++20, no OpenCV)
//
// Upstream AALC finds two kinds of UI signal with colour masks:
//   * get_floor.py   — the red CLEAR stamp on the floor-progress diamonds
//   * get_prize.py   — the dark-red "unclaimed" dot on pass missions
//   * event_handling — high-saturation red level badges must be removed before
//                      grey template matching (black_out_red)
// Both run on the RGBA frame here, identically on the host and on Android.
// ---------------------------------------------------------------------------

/// One 8-connected red component found inside a device-pixel ROI.
struct ColorRegion {
    int x = 0;    ///< bounding box, device pixels
    int y = 0;
    int w = 0;
    int h = 0;
    int cx = 0;   ///< centroid (rounded mean), device pixels
    int cy = 0;
    int area = 0; ///< matching pixel count
};

/**
 * Finds red blobs inside a device-pixel ROI `[rx, ry, rw, rh]` (clamped to the
 * frame; a non-positive width/height yields no regions).
 *
 * Pixel predicate, all channels 0..255:
 *
 *     r >= r_min && (r - max(g, b)) >= r_minus_gb_min &&
 *     g <= g_max && b <= b_max
 *
 * Matching pixels are grouped with 8-connected labelling; components with
 * `area >= min_area` survive. Centroids closer than `min_dist` px collapse
 * onto the larger component (same merge rule as upstream
 * `ImageUtils.match_color_regions`). The survivors are returned sorted by
 * `(cx, cy)`.
 *
 * ROI, `min_area` and `min_dist` are device pixels: callers scale the 1440p
 * baseline values themselves, exactly like `auto.find_regions_by_color`.
 *
 * Upstream presets:
 *   get_floor.py  r_min 190, r-min(g,b) 60,  g_max 255, b_max 255, area 300
 *   get_prize.py  r_min 110, r-min(g,b) 100, g_max 30,  b_max 30,  area 500
 */
[[nodiscard]] std::vector<ColorRegion> findRedRegions(
    const FrameView& frame, int rx, int ry, int rw, int rh, int r_min,
    int r_minus_gb_min, int g_max, int b_max, int min_area, int min_dist);

/**
 * Copies `frame` into tightly packed RGBA8888 (`width * height * 4`) and blacks
 * out high-saturation red inside the clamped device-space ROI `[rx, ry, rw, rh]`.
 *
 * Matches upstream `event_handling.py::black_out_red`: a pixel is red when its
 * OpenCV-scale hue is `H <= 4 || H >= 175` (8-bit, 0..179) and its saturation
 * is `S >= 90` (0..255). Masked pixels become `(0, 0, 0, 255)`; every other
 * pixel is copied verbatim.
 */
void blackOutRedRgba(std::vector<uint8_t>& rgba_out, const FrameView& frame,
                     int rx, int ry, int rw, int rh);

/// ROI-scoped normalised-SAD template matcher.
///
/// Search is two-stage: a coarse pass with `search_stride` cells, then a
/// 3x3 refinement. Brightness is compensated per candidate window using the
/// luma integral image (so a global brightness shift cannot break a match),
/// and the residual SAD is normalised by the template's own mean absolute
/// deviation. That makes a featureless patch score ~0 instead of the ~0.8 a
/// plain SAD would give, which is what keeps grey loading screens from being
/// mistaken for coloured anchors.
class TemplateMatcher {
public:
    TemplateMatcher(LumaTemplate tmpl, float threshold = 0.80f,
                    int search_stride = 2) noexcept;

    /// Search `roi` (grid coordinates). An empty ROI means the whole grid.
    [[nodiscard]] MatchResult match(const LumaFrame& frame,
                                    const GridRect& roi) const;

    [[nodiscard]] const LumaTemplate& tmpl() const noexcept { return tmpl_; }
    [[nodiscard]] float threshold() const noexcept { return threshold_; }
    [[nodiscard]] int searchStride() const noexcept { return stride_; }

private:
    [[nodiscard]] float scoreAt(const LumaFrame& frame, int gx, int gy,
                                float reject_score) const noexcept;

    LumaTemplate tmpl_;
    float threshold_;
    int stride_;
    int mean_;
    int contrast_;
};

}  // namespace aalc
