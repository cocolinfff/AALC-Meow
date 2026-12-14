// AALC-Android — native vision implementation (pure C++20, zero dependencies).
//
// Everything here runs on every processed frame, so the code avoids allocations
// in the hot path: the luma grid and its integral image are fixed-size members
// of LumaFrame, the matcher owns its template, and the scan is two-stage
// (coarse + 3x3 refine) with row-wise early termination.

#include "aalc/vision.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(AALC_WITH_OPENCV)
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#endif

namespace aalc {
namespace {

/// Keep the score in [0, 1] without a magic divisor: the SAD is normalised by
/// the template's mean absolute deviation, so an exact match scores ~1 while a
/// flat (contrast-free) patch scores ~0 regardless of absolute brightness.

[[nodiscard]] inline int clampInt(int v, int lo, int hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

}  // namespace

// ---------------------------------------------------------------------------
// LumaFrame
// ---------------------------------------------------------------------------

void LumaFrame::buildIntegral() noexcept {
    integral.fill(0);
    for (int y = 0; y < kLumaRows; ++y) {
        const uint8_t* row = pixels.data() + static_cast<std::size_t>(y) * kLumaCols;
        const uint32_t above = static_cast<uint32_t>(y) * kLumaIntegralStride;
        const uint32_t here = above + kLumaIntegralStride;
        uint32_t row_sum = 0;
        for (int x = 0; x < kLumaCols; ++x) {
            row_sum += row[x];
            integral[here + static_cast<std::size_t>(x) + 1] =
                integral[above + static_cast<std::size_t>(x) + 1] + row_sum;
        }
    }
}

uint32_t LumaFrame::windowSum(int x, int y, int w, int h) const noexcept {
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > kLumaCols ||
        y + h > kLumaRows) {
        return 0;
    }
    const std::size_t i00 = static_cast<std::size_t>(y) * kLumaIntegralStride + x;
    const std::size_t i01 = i00 + w;
    const std::size_t i10 = static_cast<std::size_t>(y + h) * kLumaIntegralStride + x;
    const std::size_t i11 = i10 + w;
    return integral[i11] - integral[i01] - integral[i10] + integral[i00];
}

GridRect LumaFrame::deviceToGrid(const Rect& r) const noexcept {
    GridRect g;
    if (r.empty() || src_width <= 0 || src_height <= 0) return g;
    const auto mapX = [this](int v) {
        return static_cast<int>((static_cast<int64_t>(v) * kLumaCols) / src_width);
    };
    const auto mapY = [this](int v) {
        return static_cast<int>((static_cast<int64_t>(v) * kLumaRows) / src_height);
    };
    g.x = clampInt(mapX(r.x), 0, kLumaCols);
    g.y = clampInt(mapY(r.y), 0, kLumaRows);
    const int right = clampInt(mapX(r.x + r.width), 0, kLumaCols);
    const int bottom = clampInt(mapY(r.y + r.height), 0, kLumaRows);
    g.width = right - g.x;
    g.height = bottom - g.y;
    if (g.width <= 0 || g.height <= 0) return GridRect{};
    return g;
}

int LumaFrame::deviceX(double grid_x) const noexcept {
    if (src_width <= 0) return static_cast<int>(std::lround(grid_x * 8.0));
    return static_cast<int>(
        std::lround(grid_x * static_cast<double>(src_width) / kLumaCols));
}

int LumaFrame::deviceY(double grid_y) const noexcept {
    if (src_height <= 0) return static_cast<int>(std::lround(grid_y * 8.0));
    return static_cast<int>(
        std::lround(grid_y * static_cast<double>(src_height) / kLumaRows));
}

void downsampleToLuma(const FrameView& frame, LumaFrame& out) noexcept {
    out.src_width = frame.width;
    out.src_height = frame.height;
    if (!frame.valid()) {
        out.pixels.fill(0);
        out.buildIntegral();
        return;
    }

    // Point sample at cell centres. For the canonical 1280x720 this is a
    // clean 8x8 block decimation; other sizes still land inside the frame.
    for (int gy = 0; gy < kLumaRows; ++gy) {
        const int sy = clampInt(
            static_cast<int>((2LL * gy + 1) * frame.height / (2LL * kLumaRows)),
            0, frame.height - 1);
        const uint8_t* src = frame.rgba_data + static_cast<std::ptrdiff_t>(sy) * frame.stride;
        uint8_t* row = out.pixels.data() + static_cast<std::size_t>(gy) * kLumaCols;
        for (int gx = 0; gx < kLumaCols; ++gx) {
            const int sx = clampInt(
                static_cast<int>((2LL * gx + 1) * frame.width / (2LL * kLumaCols)),
                0, frame.width - 1);
            const uint8_t* px = src + static_cast<std::ptrdiff_t>(sx) * 4;
            row[gx] = lumaOf(px[0], px[1], px[2]);
        }
    }
    out.buildIntegral();
}

// ---------------------------------------------------------------------------
// FrameDiffFilter
// ---------------------------------------------------------------------------

void FrameDiffFilter::reset() noexcept {
    previous_pixels_.fill(0);
    previous_width_ = 0;
    previous_height_ = 0;
    has_previous_ = false;
}

FrameDiffFilter::Result FrameDiffFilter::analyze(const FrameView& frame,
                                                LumaFrame& out) {
    if (!frame.valid()) {
        out = LumaFrame{};
        return Result{false, 0.0f};
    }

    downsampleToLuma(frame, out);

    if (!has_previous_ || previous_width_ != out.src_width ||
        previous_height_ != out.src_height) {
        previous_pixels_ = out.pixels;
        previous_width_ = out.src_width;
        previous_height_ = out.src_height;
        has_previous_ = true;
        return Result{true, 0.0f};
    }

    const uint8_t* now = out.pixels.data();
    const uint8_t* prev = previous_pixels_.data();
    uint32_t sum = 0;
    for (std::size_t i = 0; i < static_cast<std::size_t>(kLumaPixels); ++i) {
        const int d = static_cast<int>(now[i]) - static_cast<int>(prev[i]);
        sum += static_cast<uint32_t>(d < 0 ? -d : d);
    }
    previous_pixels_ = out.pixels;

    const float mean = static_cast<float>(sum) / static_cast<float>(kLumaPixels);
    return Result{mean >= static_cast<float>(threshold), mean};
}

// ---------------------------------------------------------------------------
// HSV colour verification
// ---------------------------------------------------------------------------

namespace {

struct Hsv {
    float h = 0.0f;
    float s = 0.0f;
    float v = 0.0f;
};

[[nodiscard]] Hsv rgbToHsv(uint8_t r8, uint8_t g8, uint8_t b8) noexcept {
    const float r = r8 / 255.0f;
    const float g = g8 / 255.0f;
    const float b = b8 / 255.0f;
    const float max = std::max({r, g, b});
    const float min = std::min({r, g, b});
    const float delta = max - min;

    Hsv out;
    out.v = max;
    out.s = max <= 0.0f ? 0.0f : delta / max;
    if (delta <= 1e-6f) {
        out.h = 0.0f;
        return out;
    }
    float hue;
    if (max == r) {
        hue = 60.0f * std::fmod((g - b) / delta + 6.0f, 6.0f);
    } else if (max == g) {
        hue = 60.0f * ((b - r) / delta + 2.0f);
    } else {
        hue = 60.0f * ((r - g) / delta + 4.0f);
    }
    out.h = hue;
    return out;
}

[[nodiscard]] float hueDistance(float a, float b) noexcept {
    float d = std::fabs(a - b);
    if (d > 180.0f) d = 360.0f - d;
    return d;
}

}  // namespace

float hsvColorRatio(const FrameView& frame, int center_x, int center_y,
                    int radius, const HsvSpec& spec) noexcept {
    if (!spec.enabled() || !frame.valid() || radius <= 0) return 0.0f;

    const int r2 = radius * radius;
    uint32_t samples = 0;
    uint32_t in_band = 0;
    // Sample every 2nd pixel on both axes: a 24 px disc covers ~450 samples,
    // which is plenty of evidence for a ratio check and stays far below 0.2 ms.
    for (int dy = -radius; dy <= radius; dy += 2) {
        const int y = center_y + dy;
        if (y < 0 || y >= frame.height) continue;
        for (int dx = -radius; dx <= radius; dx += 2) {
            if (dx * dx + dy * dy > r2) continue;
            const int x = center_x + dx;
            if (x < 0 || x >= frame.width) continue;
            const uint8_t* px = frame.pixel(x, y);
            const Hsv hsv = rgbToHsv(px[0], px[1], px[2]);
            ++samples;
            if (hsv.s < spec.min_saturation || hsv.v < spec.min_value) continue;
            if (hueDistance(hsv.h, static_cast<float>(spec.hue_deg)) <=
                static_cast<float>(spec.hue_tolerance_deg)) {
                ++in_band;
            }
        }
    }
    if (samples == 0) return 0.0f;
    return static_cast<float>(in_band) / static_cast<float>(samples);
}

// ---------------------------------------------------------------------------
// Red-mask primitives (pure C++20)
// ---------------------------------------------------------------------------

namespace {

/// Clamps a POSIX-style ROI `[x, y, w, h]` onto the frame.
/// Returns false (and clears the outputs) when nothing overlaps.
bool clampRoi(const FrameView& frame, int rx, int ry, int rw, int rh,
              int* out_x, int* out_y, int* out_w, int* out_h) noexcept {
    *out_x = 0;
    *out_y = 0;
    *out_w = 0;
    *out_h = 0;
    if (!frame.valid() || rw <= 0 || rh <= 0) return false;
    // 64-bit math so `rx + rw` cannot overflow for hostile inputs.
    const int64_t left = std::max<int64_t>(0, rx);
    const int64_t top = std::max<int64_t>(0, ry);
    const int64_t right =
        std::min<int64_t>(frame.width, static_cast<int64_t>(rx) + rw);
    const int64_t bottom =
        std::min<int64_t>(frame.height, static_cast<int64_t>(ry) + rh);
    if (right <= left || bottom <= top) return false;
    *out_x = static_cast<int>(left);
    *out_y = static_cast<int>(top);
    *out_w = static_cast<int>(right - left);
    *out_h = static_cast<int>(bottom - top);
    return true;
}

}  // namespace

std::vector<ColorRegion> findRedRegions(
    const FrameView& frame, int rx, int ry, int rw, int rh, int r_min,
    int r_minus_gb_min, int g_max, int b_max, int min_area, int min_dist) {
    std::vector<ColorRegion> regions;
    int ox = 0;
    int oy = 0;
    int ow = 0;
    int oh = 0;
    if (!clampRoi(frame, rx, ry, rw, rh, &ox, &oy, &ow, &oh)) return regions;

    // 1. Mask. Values double as the connectivity "visited" flags: 1 = match,
    //    2 = already labelled, 0 = no match.
    std::vector<uint8_t> mask(static_cast<std::size_t>(ow) * oh, 0);
    for (int y = 0; y < oh; ++y) {
        const uint8_t* row = frame.pixel(ox, oy + y);
        uint8_t* out = mask.data() + static_cast<std::size_t>(y) * ow;
        for (int x = 0; x < ow; ++x) {
            const int r = row[x * 4 + 0];
            const int g = row[x * 4 + 1];
            const int b = row[x * 4 + 2];
            if (r >= r_min && (r - std::max(g, b)) >= r_minus_gb_min &&
                g <= g_max && b <= b_max) {
                out[x] = 1;
            }
        }
    }

    // 2. 8-connected labelling, one flood fill per component.
    std::vector<int> stack;
    std::vector<ColorRegion> found;
    for (int y = 0; y < oh; ++y) {
        for (int x = 0; x < ow; ++x) {
            const std::size_t seed = static_cast<std::size_t>(y) * ow + x;
            if (mask[seed] != 1) continue;

            ColorRegion region;
            int64_t sum_x = 0;
            int64_t sum_y = 0;
            int min_x = x;
            int max_x = x;
            int min_y = y;
            int max_y = y;

            stack.clear();
            stack.push_back(static_cast<int>(seed));
            mask[seed] = 2;
            while (!stack.empty()) {
                const int index = stack.back();
                stack.pop_back();
                const int px = index % ow;
                const int py = index / ow;
                ++region.area;
                sum_x += px;
                sum_y += py;
                min_x = std::min(min_x, px);
                max_x = std::max(max_x, px);
                min_y = std::min(min_y, py);
                max_y = std::max(max_y, py);

                const int y0 = std::max(0, py - 1);
                const int y1 = std::min(oh - 1, py + 1);
                const int x0 = std::max(0, px - 1);
                const int x1 = std::min(ow - 1, px + 1);
                for (int ny = y0; ny <= y1; ++ny) {
                    for (int nx = x0; nx <= x1; ++nx) {
                        const std::size_t n =
                            static_cast<std::size_t>(ny) * ow + nx;
                        if (mask[n] != 1) continue;
                        mask[n] = 2;
                        stack.push_back(static_cast<int>(n));
                    }
                }
            }

            if (region.area < min_area) continue;
            region.x = min_x + ox;
            region.y = min_y + oy;
            region.w = max_x - min_x + 1;
            region.h = max_y - min_y + 1;
            region.cx = static_cast<int>(std::lround(
                            static_cast<double>(sum_x) / region.area)) + ox;
            region.cy = static_cast<int>(std::lround(
                            static_cast<double>(sum_y) / region.area)) + oy;
            found.push_back(region);
        }
    }

    // 3. Centroid merge: walk larger components first and drop any whose
    //    centroid lies within `min_dist` of an already-kept one (upstream
    //    `match_color_regions` keeps `hypot > min_dist`).
    std::stable_sort(found.begin(), found.end(),
                     [](const ColorRegion& a, const ColorRegion& b) {
                         return a.area > b.area;
                     });
    const int64_t merge_sq =
        static_cast<int64_t>(std::max(0, min_dist)) * std::max(0, min_dist);
    for (const ColorRegion& candidate : found) {
        bool suppressed = false;
        for (const ColorRegion& kept : regions) {
            const int64_t dx = candidate.cx - kept.cx;
            const int64_t dy = candidate.cy - kept.cy;
            if (dx * dx + dy * dy <= merge_sq) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) regions.push_back(candidate);
    }

    std::sort(regions.begin(), regions.end(),
              [](const ColorRegion& a, const ColorRegion& b) {
                  if (a.cx != b.cx) return a.cx < b.cx;
                  return a.cy < b.cy;
              });
    return regions;
}

void blackOutRedRgba(std::vector<uint8_t>& rgba_out, const FrameView& frame,
                     int rx, int ry, int rw, int rh) {
    rgba_out.clear();
    if (!frame.valid()) return;

    // Tightly packed copy first: the ROI pass below then edits it in place.
    const std::size_t row_bytes = static_cast<std::size_t>(frame.width) * 4;
    rgba_out.resize(row_bytes * static_cast<std::size_t>(frame.height));
    for (int y = 0; y < frame.height; ++y) {
        std::memcpy(rgba_out.data() + static_cast<std::size_t>(y) * row_bytes,
                    frame.pixel(0, y), row_bytes);
    }

    int ox = 0;
    int oy = 0;
    int ow = 0;
    int oh = 0;
    if (!clampRoi(frame, rx, ry, rw, rh, &ox, &oy, &ow, &oh)) return;

    constexpr float kBlackoutMaxHue = 4.0f;    // OpenCV 8-bit hue, 0..179
    constexpr float kBlackoutMinHue = 175.0f;
    constexpr float kBlackoutMinSat = 90.0f;   // OpenCV 8-bit saturation

    for (int y = 0; y < oh; ++y) {
        uint8_t* row = rgba_out.data() +
                       static_cast<std::size_t>(oy + y) * row_bytes +
                       static_cast<std::size_t>(ox) * 4;
        for (int x = 0; x < ow; ++x) {
            uint8_t* px = row + static_cast<std::size_t>(x) * 4;
            const Hsv hsv = rgbToHsv(px[0], px[1], px[2]);
            const float hue = hsv.h * 0.5f;            // degrees -> 0..179
            const float sat = hsv.s * 255.0f;
            if ((hue <= kBlackoutMaxHue || hue >= kBlackoutMinHue) &&
                sat >= kBlackoutMinSat) {
                px[0] = 0;
                px[1] = 0;
                px[2] = 0;
                px[3] = 255;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// TemplateMatcher
// ---------------------------------------------------------------------------

TemplateMatcher::TemplateMatcher(LumaTemplate tmpl, float threshold,
                                 int search_stride) noexcept
    : tmpl_(std::move(tmpl)),
      threshold_(threshold),
      stride_(std::max(1, search_stride)),
      mean_(0),
      contrast_(1) {
    if (!tmpl_.pixels.empty()) {
        uint64_t sum = 0;
        for (uint8_t v : tmpl_.pixels) sum += v;
        mean_ = static_cast<int>(sum / tmpl_.pixels.size());
        uint64_t deviation = 0;
        for (uint8_t v : tmpl_.pixels) {
            const int d = static_cast<int>(v) - mean_;
            deviation += static_cast<uint64_t>(d < 0 ? -d : d);
        }
        contrast_ = std::max(1, static_cast<int>(deviation / tmpl_.pixels.size()));
    }
}

float TemplateMatcher::scoreAt(const LumaFrame& frame, int gx, int gy,
                               float reject_score) const noexcept {
    const int w = tmpl_.width;
    const int h = tmpl_.height;
    const int n = w * h;
    const int cand_sum = static_cast<int>(frame.windowSum(gx, gy, w, h));
    const int offset = mean_ - cand_sum / n;

    const int denom = n * contrast_;
    // Positions that cannot beat `reject_score` abort as soon as their
    // accumulated patch error crosses the bar.
    const int reject_sad =
        static_cast<int>((1.0f - reject_score) * static_cast<float>(denom));

    int32_t sad = 0;
    for (int y = 0; y < h; ++y) {
        const uint8_t* cand = frame.pixels.data() +
                              static_cast<std::size_t>(gy + y) * kLumaCols + gx;
        const uint8_t* tpl = tmpl_.pixels.data() + static_cast<std::size_t>(y) * w;
        int32_t row_sad = 0;
        for (int x = 0; x < w; ++x) {
            const int shifted = clampInt(static_cast<int>(cand[x]) + offset, 0, 255);
            const int d = static_cast<int>(tpl[x]) - shifted;
            row_sad += d < 0 ? -d : d;
        }
        sad += row_sad;
        if (sad > reject_sad) return 0.0f;
    }
    const float score = 1.0f - static_cast<float>(sad) /
                                   static_cast<float>(denom);
    return score < 0.0f ? 0.0f : score;
}

MatchResult TemplateMatcher::match(const LumaFrame& frame,
                                   const GridRect& roi_in) const {
    MatchResult result;
    if (!tmpl_.valid() || frame.src_width <= 0) return result;

    GridRect roi = roi_in.empty() ? GridRect{0, 0, kLumaCols, kLumaRows} : roi_in;
    roi.x = clampInt(roi.x, 0, kLumaCols);
    roi.y = clampInt(roi.y, 0, kLumaRows);
    roi.width = clampInt(roi.width, 0, kLumaCols - roi.x);
    roi.height = clampInt(roi.height, 0, kLumaRows - roi.y);
    if (roi.width < tmpl_.width || roi.height < tmpl_.height) return result;

    const int max_x = roi.right() - tmpl_.width;
    const int max_y = roi.bottom() - tmpl_.height;

#if defined(AALC_WITH_OPENCV)
    // Optional acceleration hook. Not required to build: the pure C++ path
    // below is the default and is already ~10x under the 30 ms budget.
    {
        const cv::Rect window(roi.x, roi.y, roi.width, roi.height);
        cv::Mat grid(kLumaRows, kLumaCols, CV_8UC1,
                     const_cast<uint8_t*>(frame.pixels.data()));
        cv::Mat src = grid(window);
        cv::Mat tpl(tmpl_.height, tmpl_.width, CV_8UC1,
                    const_cast<uint8_t*>(tmpl_.pixels.data()));
        cv::Mat out;
        cv::matchTemplate(src, tpl, out, cv::TM_CCOEFF_NORMED);
        double min_v = 0.0, max_v = 0.0;
        cv::Point min_loc, max_loc;
        cv::minMaxLoc(out, &min_v, &max_v, &min_loc, &max_loc);
        if (max_v > 0.0) {
            result.grid_x = roi.x + max_loc.x;
            result.grid_y = roi.y + max_loc.y;
            result.score = static_cast<float>(max_v);
            result.found = result.score >= threshold_;
            result.center_x = frame.deviceX(result.grid_x + tmpl_.width / 2.0);
            result.center_y = frame.deviceY(result.grid_y + tmpl_.height / 2.0);
            return result;
        }
    }
#endif

    float best = 0.0f;
    int best_x = roi.x;
    int best_y = roi.y;

    for (int gy = roi.y; gy <= max_y; gy += stride_) {
        for (int gx = roi.x; gx <= max_x; gx += stride_) {
            const float score = scoreAt(frame, gx, gy, best);
            if (score > best) {
                best = score;
                best_x = gx;
                best_y = gy;
            }
        }
    }

    // 3x3 refine around the coarse winner (stride 1, so nothing is missed
    // between coarse samples).
    for (int dy = -1; dy <= 1; ++dy) {
        const int gy = best_y + dy;
        if (gy < roi.y || gy > max_y) continue;
        for (int dx = -1; dx <= 1; ++dx) {
            const int gx = best_x + dx;
            if (gx < roi.x || gx > max_x) continue;
            if (dx == 0 && dy == 0) continue;
            const float score = scoreAt(frame, gx, gy, best);
            if (score > best) {
                best = score;
                best_x = gx;
                best_y = gy;
            }
        }
    }

    result.grid_x = best_x;
    result.grid_y = best_y;
    result.score = best;
    result.found = best >= threshold_;
    result.center_x = frame.deviceX(best_x + tmpl_.width / 2.0);
    result.center_y = frame.deviceY(best_y + tmpl_.height / 2.0);
    return result;
}

}  // namespace aalc
