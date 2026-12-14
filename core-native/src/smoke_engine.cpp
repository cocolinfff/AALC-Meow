// AALC-Android — minimal runnable climbing engine (RFC-001 §5).
//
// This is the vertical slice: real frame gating, real template matching, real
// state transitions, real jittered taps, real latency telemetry. It is NOT the
// full mirror-dungeon brain and deliberately has no YAML/asset pipeline yet.

#include "aalc/smoke_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <utility>

namespace aalc {
namespace {

constexpr int kMaxTapLog = 256;

// --- synthetic MVP anchor sprites -----------------------------------------
// Intensity 0..255. Paint (255,255,255) keeps luma == intensity; coloured
// paints trade peak brightness for a solid HSV hue (used by the colour guard).

PatternSprite makeSprite(int width, int height,
                         const std::function<uint8_t(int, int)>& fn) {
    PatternSprite sprite;
    sprite.width = width;
    sprite.height = height;
    sprite.intensity.resize(static_cast<std::size_t>(width) * height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            sprite.intensity[static_cast<std::size_t>(y) * width + x] = fn(x, y);
        }
    }
    return sprite;
}

/// Guard toggle: bright frame, dark body, "checkmark" knob on the left.
PatternSprite guardSprite() {
    return makeSprite(18, 9, [](int x, int y) -> uint8_t {
        if (x == 0 || x == 17 || y == 0 || y == 8) return 195;
        if (x >= 3 && x <= 6 && y >= 3 && y <= 5) return 240;
        if (x >= 11 && x <= 13 && y >= 2 && y <= 6) return 170;
        return 55;
    });
}

/// Win-rate panel: three bright bands + a dark left gutter.
PatternSprite winrateSprite() {
    return makeSprite(22, 11, [](int x, int y) -> uint8_t {
        if (x <= 1) return 120;
        if (x >= 3 && x <= 18 &&
            (y == 1 || y == 2 || y == 5 || y == 6 || y == 9)) {
            return 250;
        }
        if (x >= 3 && x <= 18 && y >= 3 && y <= 4) return 70;
        return 40;
    });
}

/// Start button: right-pointing filled arrow.
PatternSprite startSprite() {
    return makeSprite(20, 11, [](int x, int y) -> uint8_t {
        const int reach = 3 + (5 - std::abs(y - 5)) * 2;  // 3..13
        if (x >= 4 && x <= reach) return 250;
        if (y == 0 || y == 10) return 90;
        return 40;
    });
}

/// Result banner: two bright bands separated by a dark divider.
PatternSprite resultSprite() {
    return makeSprite(36, 9, [](int /*x*/, int y) -> uint8_t {
        if (y == 0 || y == 8) return 55;
        if (y >= 1 && y <= 3) return 245;
        if (y == 4) return 60;
        if (y >= 5 && y <= 7) return 210;
        return 55;
    });
}

/// Disconnect banner: red warning stripes, visually very different from a win.
PatternSprite disconnectSprite() {
    return makeSprite(42, 10, [](int x, int y) -> uint8_t {
        if (y == 0 || y == 9) return 90;
        if (y >= 2 && y <= 7 && ((x / 5) % 2 == 0)) return 250;
        return 45;
    });
}

/// Reconnect button: frame + centered arrow.
PatternSprite reconnectSprite() {
    return makeSprite(22, 11, [](int x, int y) -> uint8_t {
        if (x == 0 || x == 21 || y == 0 || y == 10) return 200;
        if (x >= 8 && x <= 12 && y >= 4 && y <= 6) return 240;
        if (x >= 13 && x <= 16 && y >= 3 && y <= 7) return 240;
        return 60;
    });
}

AnchorSpec makeAnchor(std::string name, CoreState state, GridRect where,
                      PatternSprite sprite, PaintColor paint, float threshold,
                      HsvSpec color, int margin_cells = 4) {
    AnchorSpec spec;
    spec.name = std::move(name);
    spec.state = state;
    spec.expected = where;
    spec.search = where.expanded(margin_cells);
    spec.sprite = std::move(sprite);
    spec.paint = paint;
    spec.tmpl = makeLumaTemplate(spec.sprite, spec.paint);
    spec.threshold = threshold;
    spec.color = color;
    spec.tap_duration_ms = 60;
    spec.tap_dx = 0;
    spec.tap_dy = 0;
    return spec;
}

}  // namespace

// ---------------------------------------------------------------------------
// AnchorSet
// ---------------------------------------------------------------------------

int AnchorSpec::tapCenterX(int frame_width) const noexcept {
    if (frame_width <= 0) frame_width = 1280;
    return static_cast<int>(std::lround(
               (expected.x + expected.width / 2.0) * frame_width / kLumaCols)) +
           tap_dx;
}

int AnchorSpec::tapCenterY(int frame_height) const noexcept {
    if (frame_height <= 0) frame_height = 720;
    return static_cast<int>(std::lround(
               (expected.y + expected.height / 2.0) * frame_height / kLumaRows)) +
           tap_dy;
}

std::vector<AnchorSpec> buildDefaultAnchors() {
    std::vector<AnchorSpec> anchors;
    anchors.reserve(6);

    // Lobby: the "guard" toggle that must be on before a run can start.
    anchors.push_back(makeAnchor("guard", CoreState::CheckGuard, GridRect{19, 27, 18, 9},
                                 guardSprite(), PaintColor{255, 255, 255}, 0.82f,
                                 HsvSpec{}));

    // Combat panel: green win-rate bands (HSV ~138 deg).
    HsvSpec green;
    green.hue_deg = 138;
    green.hue_tolerance_deg = 26;
    green.min_ratio = 0.20f;
    anchors.push_back(makeAnchor("winrate", CoreState::CombatWinrate,
                                 GridRect{99, 52, 22, 11}, winrateSprite(),
                                 PaintColor{0, 235, 70}, 0.80f, green));

    // Combat panel: cyan start arrow (HSV ~191 deg).
    HsvSpec cyan;
    cyan.hue_deg = 191;
    cyan.hue_tolerance_deg = 26;
    cyan.min_ratio = 0.20f;
    anchors.push_back(makeAnchor("start", CoreState::CombatStart,
                                 GridRect{125, 68, 20, 11}, startSprite(),
                                 PaintColor{0, 210, 255}, 0.80f, cyan));

    // Result banner: warm gold (paint 255,235,120 => HSV ~51 deg).
    HsvSpec yellow;
    yellow.hue_deg = 51;
    yellow.hue_tolerance_deg = 26;
    yellow.min_ratio = 0.20f;
    anchors.push_back(makeAnchor("result", CoreState::WaitResult,
                                 GridRect{62, 29, 36, 9}, resultSprite(),
                                 PaintColor{255, 235, 120}, 0.80f, yellow));

    // Disconnect banner: saturated red (HSV ~0 deg). Detected while waiting.
    HsvSpec red;
    red.hue_deg = 0;
    red.hue_tolerance_deg = 24;
    red.min_ratio = 0.20f;
    anchors.push_back(makeAnchor("disconnect_banner", CoreState::WaitResult,
                                 GridRect{59, 45, 42, 10}, disconnectSprite(),
                                 PaintColor{230, 40, 40}, 0.78f, red));

    // Reconnect button: grey, shown on the recovery screen.
    anchors.push_back(makeAnchor("reconnect_button",
                                 CoreState::ReconnectRecovery, GridRect{30, 55, 22, 11},
                                 reconnectSprite(), PaintColor{255, 255, 255},
                                 0.82f, HsvSpec{}));

    return anchors;
}

// ---------------------------------------------------------------------------
// SmokeEngine
// ---------------------------------------------------------------------------

SmokeEngine::SmokeEngine(IDeviceBridge& bridge, IEventSink& sink,
                         EngineConfig config, std::vector<AnchorSpec> anchors)
    : bridge_(bridge),
      sink_(sink),
      config_(config),
      anchors_(std::move(anchors)),
      diff_(config.frame_diff_threshold),
      rng_(config.seed) {
    matchers_.reserve(anchors_.size());
    for (const AnchorSpec& spec : anchors_) {
        matchers_.emplace_back(spec.tmpl, spec.threshold);
    }
    telemetry_.cadence_ms = cadenceForStateUnlocked(state_);
}

SmokeEngine::~SmokeEngine() { stop(); }

bool SmokeEngine::start(const std::string& mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        emitLogUnlocked(LogLevel::Warn, "engine", "start() called while running");
        return false;
    }

    running_ = true;
    dry_run_ = config_.dry_run || (mode == "observe");
    diff_.reset();
    static_run_ = 0;
    invalid_run_ = 0;
    timeout_reported_ = false;
    last_push_ms_ = nowMillis();
    rng_.seed(config_.seed);

    emitLogUnlocked(LogLevel::Info, "engine",
                    std::string("start mode=") + mode +
                        (dry_run_ ? " (observe: taps are simulated)" : ""));
    transitionUnlocked(CoreState::CheckGuard, "engine started");
    return true;
}

void SmokeEngine::stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ && state_ == CoreState::Idle) return;
    running_ = false;
    diff_.reset();
    invalid_run_ = 0;
    static_run_ = 0;
    emitLogUnlocked(LogLevel::Info, "engine", "stop requested");
    transitionUnlocked(CoreState::Idle, "engine stopped");
}

bool SmokeEngine::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

bool SmokeEngine::pushFrame(const FrameView& frame) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++telemetry_.frames_pushed;
    if (!running_) return false;

    const int64_t now = nowMillis();
    last_push_ms_ = now;
    timeout_reported_ = false;

    if (!frame.valid()) {
        ++telemetry_.frames_invalid;
        if (++invalid_run_ >= std::max(1, config_.max_invalid_frames)) {
            invalid_run_ = 0;
            emitErrorUnlocked(ErrorCode::InvalidFrame, "frame stream invalid",
                              true);
            transitionUnlocked(CoreState::ReconnectRecovery,
                               "invalid frame stream");
        }
        return false;
    }
    invalid_run_ = 0;

    const auto begin = std::chrono::steady_clock::now();

    const FrameDiffFilter::Result diff = diff_.analyze(frame, luma_);
    telemetry_.last_mean_abs_diff = diff.mean_abs_diff;

    if (!diff.changed) {
        ++telemetry_.frames_skipped_static;
        if (++static_run_ >= std::max(1, config_.max_static_frames)) {
            static_run_ = 0;
            emitErrorUnlocked(ErrorCode::CaptureLost,
                              "screen has not changed; capture may be stale",
                              true);
            transitionUnlocked(CoreState::ReconnectRecovery,
                               "static-screen watchdog");
        }
        return true;
    }
    static_run_ = 0;
    ++telemetry_.frames_processed;

    processFrameUnlocked(frame);

    const auto end = std::chrono::steady_clock::now();
    const double ms =
        std::chrono::duration<double, std::milli>(end - begin).count();
    Telemetry& t = telemetry_;
    t.last_frame_ms = ms;
    const double n = static_cast<double>(t.frames_processed);
    t.avg_frame_ms = t.avg_frame_ms + (ms - t.avg_frame_ms) / n;
    t.max_frame_ms = std::max(t.max_frame_ms, ms);
    return true;
}

void SmokeEngine::tick() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return;

    const int64_t now = nowMillis();
    if (last_push_ms_ == 0) last_push_ms_ = now;
    if (!timeout_reported_ &&
        now - last_push_ms_ > std::max(1, config_.bridge_timeout_ms)) {
        timeout_reported_ = true;
        emitErrorUnlocked(ErrorCode::BridgeTimeout,
                          "no frame received within bridge timeout", true);
        transitionUnlocked(CoreState::ReconnectRecovery,
                           "frame stream timed out");
    }
}

CoreState SmokeEngine::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

int SmokeEngine::cadenceMs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cadenceForStateUnlocked(state_);
}

Telemetry SmokeEngine::telemetry() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Telemetry copy = telemetry_;
    copy.cadence_ms = cadenceForStateUnlocked(state_);
    return copy;
}

std::vector<TapRecord> SmokeEngine::tapLog() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::vector<TapRecord>(tap_log_.begin(), tap_log_.end());
}

std::vector<AnchorSpec> SmokeEngine::anchors() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return anchors_;
}

// ---------------------------------------------------------------------------
// Internals (all called with `mutex_` held)
// ---------------------------------------------------------------------------

std::optional<SmokeEngine::AnchorHit> SmokeEngine::findForStateUnlocked(
    const FrameView& frame, CoreState state) {
    for (const AnchorSpec& spec : anchors_) {
        if (spec.state != state) continue;
        if (auto hit = findUnlocked(frame, spec.name.c_str())) return hit;
    }
    return std::nullopt;
}

std::optional<SmokeEngine::AnchorHit> SmokeEngine::findUnlocked(
    const FrameView& frame, const char* name) {
    for (std::size_t i = 0; i < anchors_.size(); ++i) {
        const AnchorSpec& spec = anchors_[i];
        if (spec.name != name) continue;

        const auto begin = std::chrono::steady_clock::now();
        const MatchResult match = matchers_[i].match(luma_, spec.search);
        const double match_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - begin)
                .count();
        updateMatchTimingUnlocked(match_ms);

        if (!match.found) return std::nullopt;

        if (spec.color.enabled()) {
            // Sample the core of the anchor (never the whole banner): a capped
            // radius keeps the HSV check at ~3k samples and avoids diluting the
            // hue ratio with background on very wide sprites.
            const int radius = std::clamp(
                static_cast<int>(spec.tmpl.width / 2.0 * frame.width / kLumaCols),
                8, 56);
            const float ratio = hsvColorRatio(frame, match.center_x,
                                              match.center_y, radius, spec.color);
            if (ratio < spec.color.min_ratio) {
                emitLogUnlocked(LogLevel::Debug, "vision",
                                spec.name + " hue-ratio " +
                                    std::to_string(ratio) + " < " +
                                    std::to_string(spec.color.min_ratio));
                return std::nullopt;
            }
        }
        return AnchorHit{&spec, match};
    }
    return std::nullopt;
}

void SmokeEngine::processFrameUnlocked(const FrameView& frame) {
    switch (state_) {
        case CoreState::CheckGuard: {
            if (auto hit = findForStateUnlocked(frame, CoreState::CheckGuard)) {
                emitLogUnlocked(LogLevel::Info, "state", "guard toggle detected");
                transitionUnlocked(CoreState::CombatWinrate,
                                   "guard ok, analysing winrate");
            } else {
                emitLogUnlocked(LogLevel::Debug, "state",
                                "waiting for guard toggle");
            }
            break;
        }
        case CoreState::CombatWinrate: {
            if (tryRecoverUnlocked(frame)) break;
            if (auto hit = findForStateUnlocked(frame, CoreState::CombatWinrate)) {
                tapAnchorUnlocked(*hit);
                transitionUnlocked(CoreState::CombatStart,
                                   "winrate accepted, tapping start");
            }
            break;
        }
        case CoreState::CombatStart: {
            if (tryRecoverUnlocked(frame)) break;
            if (auto hit = findForStateUnlocked(frame, CoreState::CombatStart)) {
                tapAnchorUnlocked(*hit);
                transitionUnlocked(CoreState::WaitResult,
                                   "combat started, waiting for result");
            }
            break;
        }
        case CoreState::WaitResult: {
            if (findUnlocked(frame, "disconnect_banner").has_value()) {
                emitErrorUnlocked(ErrorCode::CaptureLost,
                                  "disconnect banner detected", true);
                transitionUnlocked(CoreState::ReconnectRecovery,
                                   "disconnected, recovering");
            } else if (auto hit =
                           findForStateUnlocked(frame, CoreState::WaitResult)) {
                if (hit->spec->name == "result") {
                    tapAnchorUnlocked(*hit);
                    ++telemetry_.rounds_completed;
                    transitionUnlocked(CoreState::CombatWinrate,
                                       "round complete, next winrate");
                }
            }
            break;
        }
        case CoreState::ReconnectRecovery: {
            if (auto hit = findForStateUnlocked(frame,
                                                CoreState::ReconnectRecovery)) {
                tapAnchorUnlocked(*hit);
                transitionUnlocked(CoreState::CheckGuard,
                                   "reconnected, re-checking guard");
            }
            break;
        }
        case CoreState::Idle:
        default:
            break;
    }
}

bool SmokeEngine::tryRecoverUnlocked(const FrameView& frame) {
    if (!findUnlocked(frame, "disconnect_banner")) return false;
    emitErrorUnlocked(ErrorCode::CaptureLost, "disconnect banner detected", true);
    transitionUnlocked(CoreState::ReconnectRecovery,
                       "disconnected during combat");
    return true;
}

void SmokeEngine::transitionUnlocked(CoreState next, std::string detail) {
    if (state_ == next) {
        emitLogUnlocked(LogLevel::Debug, "state", detail);
        return;
    }
    const CoreState previous = state_;
    state_ = next;
    ++telemetry_.state_transitions;
    telemetry_.cadence_ms = cadenceForStateUnlocked(next);
    emitLogUnlocked(LogLevel::Info, "state",
                    std::string(stateName(previous)) + " -> " +
                        stateName(next) + " (" + detail + ")");
    sink_.onStateChanged(next, detail);
}

void SmokeEngine::emitErrorUnlocked(ErrorCode code, std::string message,
                                    bool recoverable) {
    emitLogUnlocked(recoverable ? LogLevel::Warn : LogLevel::Error, "error",
                    std::string(errorName(code)) + ": " + message);
    sink_.onError(code, message, recoverable);
}

void SmokeEngine::emitLogUnlocked(LogLevel level, std::string tag,
                                  std::string message) {
    sink_.onLog(level, tag, message);
}

bool SmokeEngine::tapAnchorUnlocked(const AnchorHit& hit) {
    const AnchorSpec& spec = *hit.spec;
    const int frame_w = luma_.src_width > 0 ? luma_.src_width : 1280;
    const int frame_h = luma_.src_height > 0 ? luma_.src_height : 720;

    const int x = std::clamp(spec.tapCenterX(frame_w) + nextJitterUnlocked(), 0,
                             frame_w - 1);
    const int y = std::clamp(spec.tapCenterY(frame_h) + nextJitterUnlocked(), 0,
                             frame_h - 1);

    TapRecord record;
    record.state = state_;
    record.anchor = spec.name;
    record.x = x;
    record.y = y;
    record.duration_ms = spec.tap_duration_ms;
    if (tap_log_.size() >= kMaxTapLog) tap_log_.pop_front();
    tap_log_.push_back(record);

    emitLogUnlocked(LogLevel::Info, "tap",
                    spec.name + " @ " + std::to_string(x) + "," +
                        std::to_string(y) + " (" +
                        std::to_string(spec.tap_duration_ms) + "ms)");
    if (dry_run_) return true;

    ++telemetry_.taps;
    if (!bridge_.tap(x, y, spec.tap_duration_ms)) {
        emitErrorUnlocked(ErrorCode::BridgeTimeout,
                          "tap rejected by device bridge: " + spec.name, true);
        return false;
    }
    return true;
}

int SmokeEngine::nextJitterUnlocked() {
    const int lo = config_.jitter_px_min;
    const int hi = std::max(lo, config_.jitter_px_max);
    if (hi <= 0) return 0;
    std::uniform_int_distribution<int> magnitude(lo, hi);
    std::uniform_int_distribution<int> sign(0, 1);
    const int m = magnitude(rng_);
    return sign(rng_) == 0 ? m : -m;
}

int SmokeEngine::cadenceForStateUnlocked(CoreState state) const {
    switch (state) {
        case CoreState::Idle:
            return config_.idle_cadence_ms;
        case CoreState::WaitResult:
            return config_.combat_wait_cadence_ms;
        default:
            return config_.active_cadence_ms;
    }
}

void SmokeEngine::updateMatchTimingUnlocked(double ms) {
    Telemetry& t = telemetry_;
    t.last_match_ms = ms;
    const double n = static_cast<double>(t.frames_processed > 0
                                             ? t.frames_processed
                                             : 1);
    t.avg_match_ms = t.avg_match_ms + (ms - t.avg_match_ms) / n;
    t.max_match_ms = std::max(t.max_match_ms, ms);
}

int64_t SmokeEngine::nowMillis() const noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace aalc
